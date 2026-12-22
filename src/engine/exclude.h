/* SPDX-License-Identifier: GPL-3.0-or-later */
/* What is never offered, and what is held until the user confirms (plan 5.5). */
#ifndef USBIPD_EXCLUDE_H
#define USBIPD_EXCLUDE_H

#include "usbdev.h"

enum excl_id {
    EX_NONE,
    /* hard */
    EX_HUB,
    EX_BT_DRIVER,
    EX_INTERNAL_BT,
    EX_INTERNAL_BUS,
    EX_SONY_HID,
    EX_SONY_ACCESSORY,
    EX_NO_PERM,
    EX_PS5_UPLINK,
    /* block */
    BL_STORAGE_MOUNTED,
    BL_CLAIM_SLOTS,
    EXCL_COUNT,
};

struct excl_verdict {
    enum excl_id hard, block;
};

struct excl_env {
    unsigned free_slots;  /* claim slots not held by usbipd */
    bool fail_closed_bus; /* see backend_ops */
};

struct excl_verdict exclude_check(const struct usb_dev_info *dev, const struct excl_env *env, bool allow_mounted);
const char *excl_name(enum excl_id id);
const char *excl_reason(enum excl_id id);

#endif
