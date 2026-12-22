/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Manual attachment rules (plan 5.1 and 5.5). Rules are ORed. */
#ifndef USBIPD_RULES_H
#define USBIPD_RULES_H

#include "control.h"
#include "json.h"
#include "usbdev.h"

enum rule_kind {
    RULE_MODEL, /* vid, pid */
    RULE_EXACT, /* vid, pid, serial */
    RULE_SLOT,
    RULE_ALL,   /* --export-all of the fake backend; never accepted from the controller */
};

struct rule {
    char name[64];
    bool enabled, allow_mounted;
    enum rule_kind kind;
    uint16_t vid, pid;
    char serial[64];
    char slot[USB_SLOT_LEN];
};

struct rule_set {
    unsigned n;
    struct rule r[USBIPD_MAX_RULES];
};

struct rule_match {
    uint32_t mask;      /* bit i: rule i's criterion matches, enabled or not */
    bool enabled;       /* an enabled rule matches */
    bool allow_mounted; /* an enabled, matching rule allows a mounted device */
};

bool rule_matches(const struct rule *r, const struct usb_dev_info *dev);
struct rule_match rules_match(const struct rule_set *set, const struct usb_dev_info *dev);
/* Parse the "rules" array of the control protocol. 0, or -1 with err set and out untouched. */
int rules_parse(const struct json *array, struct rule_set *out, char *err, size_t errsz);

#endif
