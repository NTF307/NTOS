/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* USB core (kernel-internal): the generic device and pipe model that host controllers (xhci.c now; EHCI/UHCI/OHCI later)
 * implement through struct usb_hc_ops, and that class drivers (usb_hid.c now; audio, net, storage later) bind to.
 *
 *   host controller: enumerates a device, fills struct usb_dev (descriptors, speed, ids), calls usb_bind() after
 *                    SET_CONFIGURATION and usb_unbind() when the device goes away.
 *   class driver:    registers a struct usb_driver; probe() looks at one interface, may do control transfers and open pipes;
 *                    once all drivers of the device have probed the core commits the pipes, then calls start().
 */
#ifndef NTOS_USB_H
#define NTOS_USB_H
#include <stddef.h>
#include <stdint.h>
#include "../kernel.h"

#define USB_MAX_PIPES 8
#define USB_MAX_BINDS 4

enum { USB_OK = 0, USB_EIO = -1, USB_ESTALL = -2, USB_ENOTSUP = -3, USB_ENOMEM = -4 };
enum { USB_EP_ISOCH = 1, USB_EP_BULK = 2, USB_EP_INTR = 3 };

struct usb_dev;
struct usb_pipe;

/* One endpoint descriptor, parsed. */
struct usb_ep {
    uint8_t  addr;                /* bit 7 = IN */
    uint8_t  type;                /* USB_EP_* */
    uint8_t  interval;            /* bInterval as in the descriptor */
    uint8_t  burst;               /* extra transactions per microframe (bits 12:11 of wMaxPacketSize) */
    uint16_t maxpkt;              /* bits 10:0 */
    uint8_t  maxstreams;          /* SuperSpeed companion bmAttributes[4:0] of a bulk endpoint: it supports 2^n streams (0 = none) */
    uint8_t  pipe_id;             /* UAS pipe usage descriptor (0x24) that follows the endpoint: 1 command, 2 status, 3 data-in, 4 data-out; 0 = none */
};

/* One interface (alternate setting 0) of the active configuration; d points into the configuration descriptor copy. */
struct usb_iface {
    uint8_t  num, cls, sub, proto;
    const uint8_t *d;
    uint16_t len;                 /* bytes from this interface descriptor up to the next one */
};

/* A pipe is one open endpoint. Completion runs in the controller's thread. */
struct usb_pipe {
    struct usb_dev *dev;
    struct usb_ep ep;
    uint8_t  dci, open, configured;
    void   (*done)(struct usb_pipe *p, int status, uint32_t len);     /* status: USB_OK / USB_ESTALL / USB_EIO; len = bytes transferred */
    void    *ctx;
    uint32_t reqlen;              /* length of the transfer in flight */
    volatile uint32_t sync_len;   /* usb_bulk(): result of the transfer */
    volatile int sync_status;
    volatile int sync_done;
    uint8_t  cc;                  /* controller completion code of the last transfer (diagnostics) */
    uint8_t  defer_kick;          /* isochronous: queue without telling the controller (usb_pipe_kick follows once the ring is full) */
    uint8_t  nstreams;            /* bulk streams enabled by usb_pipe_streams(): stream ids 1 .. nstreams-1 are usable (0 = plain pipe) */
    uint8_t  last_stream;         /* stream id of the transfer that completed last (set by the controller before done() runs) */
};

struct usb_hc;
struct usb_hc_ops {
    /* control transfer on endpoint 0; data is copied to/from the caller's buffer (len <= 2040); returns bytes or < 0 */
    int (*control)(struct usb_dev *d, uint8_t rtype, uint8_t req, uint16_t value, uint16_t index, void *data, uint16_t len);
    /* reserve a pipe for the endpoint (allocates its transfer ring); takes effect at commit() */
    struct usb_pipe *(*pipe_open)(struct usb_dev *d, const struct usb_ep *ep);
    /* tell the controller about every pipe opened since the last commit */
    int (*commit)(struct usb_dev *d);
    /* queue one bulk/interrupt transfer of len bytes at physical address phys */
    int (*submit)(struct usb_pipe *p, paddr_t phys, uint32_t len);
    /* clear a halted endpoint */
    void (*reset_pipe)(struct usb_pipe *p);
    /* process pending controller events (completions run from here); any thread may call it */
    void (*poll)(struct usb_hc *hc);
    /* queue one isochronous transfer (one service interval of data) of len bytes at physical address phys, ASAP after the last */
    int (*isoch)(struct usb_pipe *p, paddr_t phys, uint32_t len);
    /* ring the doorbell of a pipe whose transfers were queued with defer_kick set */
    void (*kick)(struct usb_pipe *p);
    /* drop the endpoint from the controller and free its ring */
    void (*pipe_close)(struct usb_pipe *p);
    /* bulk streams (optional): enable n streams (n = 4) on a pipe opened but not yet committed; 0 = ok. NULL / nonzero: no streams (BOT fallback) */
    int (*pipe_streams)(struct usb_pipe *p, uint32_t n);
    /* queue one bulk transfer on stream `id` (1 .. nstreams-1) of a pipe with streams */
    int (*submit_stream)(struct usb_pipe *p, uint32_t id, paddr_t phys, uint32_t len);
};

struct usb_hc {
    const struct usb_hc_ops *ops;
    void *priv;
};

struct usb_dev {
    struct usb_hc *hc;
    uint8_t  speed;               /* xHCI speed ids: 1 full, 2 low, 3 high, 4+ super */
    uint8_t  port, tier;          /* root port (0-based) and hub depth, for log lines */
    uint16_t vid, pid;
    uint8_t *cfg;                 /* copy of the configuration descriptor (kzalloc'd by the controller) */
    uint16_t cfg_len;
    uint8_t  cfg_value;
    struct usb_pipe pipe[USB_MAX_PIPES];
    struct { const struct usb_driver *drv; void *priv; } bind[USB_MAX_BINDS];
    int nbind;
    volatile int gone;            /* set by the controller before it tears the device down: waits fail at once */
    volatile int busy;            /* synchronous calls (usb_control, usb_bulk) in flight: the controller waits for 0 */
};

#define USB_M_CLASS  1
#define USB_M_SUB    2
#define USB_M_PROTO  4
#define USB_M_VIDPID 8
#define USB_M_IDFUNC 16               /* id_match(vid, pid) decides (a table of ids): wins over class matches like USB_M_VIDPID */

struct usb_driver {
    const char *name;
    uint8_t  match;               /* USB_M_* bits that must match; vid:pid wins over class matches */
    uint8_t  cls, sub, proto;
    uint16_t vid, pid;
    int  (*id_match)(uint16_t vid, uint16_t pid);               /* USB_M_IDFUNC: nonzero = this device is ours */
    /* 0 = bound (priv returned), < 0 = not for this driver */
    int  (*probe)(struct usb_dev *d, const struct usb_iface *ifc, void **priv);
    void (*start)(struct usb_dev *d, const struct usb_iface *ifc, void *priv);        /* pipes are live: queue the first transfers */
    void (*disconnect)(struct usb_dev *d, void *priv);
};

/* ---- for class drivers --------------------------------------------------------------------------------------------- */
int  usb_control(struct usb_dev *d, uint8_t rtype, uint8_t req, uint16_t value, uint16_t index, void *data, uint16_t len);
struct usb_pipe *usb_pipe_open(struct usb_dev *d, const struct usb_ep *ep, void (*done)(struct usb_pipe *, int, uint32_t), void *ctx);
int  usb_submit(struct usb_pipe *p, paddr_t phys, uint32_t len);       /* bulk, interrupt or isochronous, by the pipe's type */
int  usb_commit(struct usb_dev *d);                                    /* configure the pipes opened since the last commit */
void usb_pipe_close(struct usb_pipe *p);
/* SET_INTERFACE: select an alternate setting. Open and commit the pipes of the new setting first, close those of the old one after. */
int  usb_set_interface(struct usb_dev *d, uint8_t num, uint8_t alt);
/* the descriptor range of interface num, alternate setting alt, in the active configuration; 0 on success */
int  usb_find_alt(const struct usb_dev *d, uint8_t num, uint8_t alt, struct usb_iface *out);
/* Synchronous bulk transfer from any thread (open the pipe with done = NULL). 0 = ok (*actual bytes), -1 error or timeout,
 * -2 device gone, -3 stalled (endpoint reset and halt cleared). */
int  usb_bulk(struct usb_pipe *p, paddr_t phys, uint32_t len, uint32_t *actual, uint32_t timeout_ms);
void usb_pipe_reset(struct usb_pipe *p);
/* Bulk streams: 0 = enabled on the not yet committed pipe (nstreams = n), nonzero = the controller or the endpoint cannot */
int  usb_pipe_streams(struct usb_pipe *p, uint32_t n);
int  usb_submit_stream(struct usb_pipe *p, uint32_t id, paddr_t phys, uint32_t len);
/* nth endpoint of the interface matching direction (1 in, 0 out, -1 any) and type (0 = any); 0 on success */
int  usb_find_ep(const struct usb_iface *ifc, int dir_in, int type, int n, struct usb_ep *out);
/* first class/vendor descriptor of the given type inside the interface (e.g. 0x21 = HID), or NULL */
const uint8_t *usb_find_desc(const struct usb_iface *ifc, uint8_t type);

/* ---- for host controllers ------------------------------------------------------------------------------------------ */
void usb_core_init(void);                     /* registers the built-in class drivers (once) */
int  usb_register(const struct usb_driver *drv);
int  usb_bind(struct usb_dev *d);             /* after SET_CONFIGURATION: probe, commit, start; returns the number of bound interfaces */
void usb_unbind(struct usb_dev *d);           /* before the device goes away: disconnect every bound driver */

/* HID class driver */
void usb_ecm_register(void);                  /* CDC Ethernet (ECM) -> ntos_netdev */
void usb_ure_register(void);                  /* Realtek RTL8152/8153 USB Ethernet -> ntos_netdev */
void usb_axen_register(void);                 /* ASIX AX88179/AX88178A USB Ethernet -> ntos_netdev */
void usb_msc_register(void);                  /* mass storage (Bulk-Only Transport + SCSI) -> block devices "usb0".. */
int  usb_vendor_id_known(uint16_t vid, uint16_t pid);   /* 1 if a USB_M_IDFUNC driver claims the device: the controller then picks its vendor-specific configuration over a CDC one */
int  usb_probing(void);                       /* 1 while the controllers are still doing their first port scans */
void usb_hid_register(void);
void usb_audio_register(void);                /* USB Audio Class 1 output */
void usb_hid_poll(void);                      /* key repeat; call every few ms from the controller thread */

#endif
