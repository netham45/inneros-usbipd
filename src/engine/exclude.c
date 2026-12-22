/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "exclude.h"

#include <string.h>

/* The APU's controllers are 1022:13xx; the south bridge's carries the console's own Bluetooth. */
#define SALINA_VENDOR 0x104d
#define SALINA_DEVICE 0x9108
#define SONY_VENDOR 0x054c

static const struct {
    const char *name, *reason;
} table[EXCL_COUNT] = {
    [EX_NONE] = { "", "" },
    [EX_HUB] = { "hub", "hubs are never offered" },
    [EX_BT_DRIVER] = { "bt-driver", "the PS5's Bluetooth driver owns it" },
    [EX_INTERNAL_BT] = { "internal-bt-class", "Bluetooth radio on an internal bus" },
    [EX_INTERNAL_BUS] = { "internal-bus", "on the console's internal USB controller" },
    [EX_SONY_HID] = { "sony-hid", "Sony input device used by the console" },
    [EX_SONY_ACCESSORY] = { "sony-accessory-driver", "Sony system accessory" },
    [EX_NO_PERM] = { "no-perm-quirk", "the system refuses user access to it" },
    [EX_PS5_UPLINK] = { "ps5-uplink", "the PS5's own network goes through this adapter" },
    [BL_STORAGE_MOUNTED] = { "storage-mounted", "the PS5 has this drive mounted" },
    [BL_CLAIM_SLOTS] = { "claim-slots", "not enough free claim slots" },
};

const char *excl_name(enum excl_id id) { return table[id].name; }
const char *excl_reason(enum excl_id id) { return table[id].reason; }

/* A driver unit name is the driver's name followed by its unit number. */
static bool driver_is(const char *unit, const char *name)
{
    size_t n = strlen(name);
    return !strncmp(unit, name, n) && unit[n] >= '0' && unit[n] <= '9' && strspn(unit + n, "0123456789") == strlen(unit + n);
}

static bool any_driver_prefix(const struct usb_dev_info *d, const char *prefix)
{
    for (unsigned i = 0; i < d->nifaces; i++)
        if (!strncmp(d->iface[i].driver, prefix, strlen(prefix))) return true;
    return false;
}

static bool sony_accessory(const struct usb_dev_info *d)
{
    static const char *const names[] = { "camera_dfu", "usb_dongle", "ujedi_dfu", "luke", "mas", "s3da" };
    if (any_driver_prefix(d, "hmd")) return true;
    for (unsigned i = 0; i < d->nifaces; i++)
        for (size_t k = 0; k < sizeof(names) / sizeof(names[0]); k++)
            if (driver_is(d->iface[i].driver, names[k])) return true;
    return false;
}

static bool has_class(const struct usb_dev_info *d, uint8_t cls)
{
    for (unsigned i = 0; i < d->nifaces; i++)
        if (d->iface[i].cls == cls) return true;
    return false;
}

static enum excl_id hard_exclusion(const struct usb_dev_info *d, const struct excl_env *env)
{
    /* Device index 1 is the root hub. The bus address is no substitute: xhci hands address 1 to real devices. */
    if (d->cls == 9 || d->index == 1) return EX_HUB;
    if (any_driver_prefix(d, "bt")) return EX_BT_DRIVER;
    bool internal = d->ctrl_known ? d->ctrl_vendor == SALINA_VENDOR && d->ctrl_device == SALINA_DEVICE
                                  : env->fail_closed_bus;
    if (internal && d->cls == 0xe0 && d->subcls == 1 && d->proto == 1) return EX_INTERNAL_BT;
    if (internal) return EX_INTERNAL_BUS;
    if (d->vid == SONY_VENDOR && has_class(d, 3)) return EX_SONY_HID;
    if (sony_accessory(d)) return EX_SONY_ACCESSORY;
    if (d->noperm) return EX_NO_PERM;
    if (d->uplink) return EX_PS5_UPLINK;
    return EX_NONE;
}

struct excl_verdict exclude_check(const struct usb_dev_info *d, const struct excl_env *env, bool allow_mounted)
{
    struct excl_verdict v = { hard_exclusion(d, env), EX_NONE };
    if (v.hard != EX_NONE) return v;
    if (d->mounted && !allow_mounted)
        v.block = BL_STORAGE_MOUNTED;
    else if (d->nifaces > env->free_slots)
        v.block = BL_CLAIM_SLOTS;
    return v;
}
