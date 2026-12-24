/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The only way the engine reaches USB hardware.
 *
 * Threads: list, probe, rescan, present, fd, next_timeout, ep_open, ep_close, submit, cancel and reap run on
 * the main loop. claim, release, control, clear_halt, set_config, set_interface and refresh may block and run
 * on a worker; the engine runs at most one of those per device and, for claim, release, set_config and
 * set_interface, has no endpoint open while they do.
 */
#ifndef USBIPD_BACKEND_H
#define USBIPD_BACKEND_H

#include "usbdev.h"

#define UB_MAX_SLOTS 64  /* transfers in flight per device */
#define UB_SHORT_OK 0x01 /* a short IN transfer is not an error */
#define UB_ZLP 0x02      /* end an OUT transfer that fills its last packet with an empty one */

struct ub_node {
    uint8_t bus, index;
};

/* One transfer. A non-isochronous transfer is one frame covering the whole buffer. */
struct ub_xfer {
    uint8_t *buf;
    uint32_t length;     /* sum of the frame lengths */
    uint32_t nframes;
    uint32_t *frame_len; /* in: bytes per frame; out: bytes transferred */
    uint32_t *frame_off; /* offset of each frame in buf */
    uint8_t flags;       /* UB_* */
    int32_t status;      /* out: 0 or a negated Linux errno; -LX_ECONNRESET only after cancel */
    uint32_t actual;     /* out: total bytes transferred */
};

struct backend;

struct backend_ops {
    const char *name;
    unsigned claim_slots;  /* interfaces that can be claimed at once */
    bool ps5_radio;        /* the system's own Bluetooth radio is a USB device (exclude.h) */
    /* Device nodes present now; returns the count, or a negated errno. */
    int (*list)(struct backend *be, struct ub_node *out, unsigned max);
    /* Describe an unclaimed device without changing it. 0 or a negated errno. */
    int (*probe)(struct backend *be, const struct ub_node *node, struct usb_dev_info *info);
    void (*rescan)(struct backend *be);

    /* Take every interface of the device away from the host's drivers, verified. On failure nothing stays
     * claimed and err says why. */
    int (*claim)(struct backend *be, const struct usb_dev_info *info, void **handle, char *err, size_t errsz);
    /* Close transfers and give the device back to the host's drivers. */
    void (*release)(struct backend *be, void *handle);
    /* 0; -ENODEV when the device is gone; -EBUSY when a host driver attached to a claimed interface. */
    int (*present)(void *handle);
    /* Current descriptors of a claimed device (after set_config). */
    int (*refresh)(void *handle, struct usb_dev_info *info);
    int (*fd)(void *handle);           /* readable when a transfer completed; -1 if there is none */
    int (*next_timeout)(void *handle); /* ms until reap should be called again without the fd; -1 never */

    /* A bulk endpoint's slot is opened once: its transfers may be longer than bufsize, and the backend moves
     * them in as many pieces as it needs. */
    /* 0, a negated Linux errno, or 1: the slot is open but the endpoint's halt must be cleared (clear_halt)
     * before its first transfer. */
    int (*ep_open)(void *handle, unsigned slot, uint8_t ep, uint32_t bufsize, uint32_t frames);
    void (*ep_close)(void *handle, unsigned slot);
    int (*submit)(void *handle, unsigned slot, struct ub_xfer *x);
    void (*cancel)(void *handle, unsigned slot); /* the transfer still completes through reap */
    /* 1 with *slot set and its ub_xfer filled, 0 when nothing completed, -ENODEV when the device is gone. */
    int (*reap)(void *handle, unsigned *slot);

    /* A control transfer. wLength of setup bytes at data. 0 or a negated Linux errno. */
    int (*control)(void *handle, const uint8_t setup[8], uint8_t *data, uint32_t *actual);
    /* slot is an open, idle slot of that endpoint, or -1. */
    int (*clear_halt)(void *handle, int slot, uint8_t ep);
    /* Change the configuration and claim the new interfaces; -EBUSY means the claim was lost. */
    int (*set_config)(void *handle, uint8_t value);
    int (*set_interface)(void *handle, uint8_t iface_index, uint8_t alt);
};

struct backend {
    const struct backend_ops *ops;
};

#endif
