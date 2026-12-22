/* SPDX-License-Identifier: GPL-3.0-or-later */
/* What is never offered, and what is held until the user confirms (plan 5.5). */
#ifndef USBIPD_EXCLUDE_H
#define USBIPD_EXCLUDE_H

#include "usbdev.h"

enum excl_id {
    EX_NONE,
    /* hard */
    EX_HUB,
    EX_INTERNAL_RADIO,
    EX_BT_DRIVER,
    EX_SONY_HID,
    EX_SONY_ACCESSORY,
    EX_NO_PERM,
    EX_PS5_UPLINK,
    EX_NO_RADIO,
    /* block */
    BL_STORAGE_MOUNTED,
    BL_CLAIM_SLOTS,
    EXCL_COUNT,
};

struct excl_verdict {
    enum excl_id hard, block;
};

struct excl_env {
    unsigned free_slots; /* claim slots not held by usbipd */
    bool ps5_radio;      /* the system has a Bluetooth radio of its own on USB (backend_ops) */
    bool radio_seen;     /* and it has been identified among the devices */
};

/* The PS5's own Bluetooth radio, or a device that cannot be told apart from it: never claimed. */
bool excl_is_internal_radio(const struct usb_dev_info *dev, bool ps5_radio);
/* This is the radio where the console has it. Until one is seen, a system with a radio offers nothing. */
bool excl_identifies_radio(const struct usb_dev_info *dev);

/* One network interface that is up and addressed, with the driver unit behind it. */
struct excl_live_if {
    char name[32];
    char unit[32]; /* "" when the system would not say which unit is behind a ue<N> */
};
/* For a default route that cannot be traced to a device: whether this may be a USB adapter in use. */
bool excl_uplink_fallback(const struct usb_dev_info *dev, const struct excl_live_if *live, unsigned n);

struct excl_verdict exclude_check(const struct usb_dev_info *dev, const struct excl_env *env, bool allow_mounted);
const char *excl_name(enum excl_id id);
const char *excl_reason(enum excl_id id);

#endif
