/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "exclude.h"

#include <string.h>

/* The console's Bluetooth radio as enumerated on firmware 10.60: MediaTek "WirelessDevice", on the first port
 * of bus 0, with no driver name on its interfaces. */
#define RADIO_VENDOR 0x0e8d
#define RADIO_PRODUCT 0x3603
#define RADIO_SLOT "0-1"
#define SONY_VENDOR 0x054c

static const struct {
    const char *name, *reason;
} table[EXCL_COUNT] = {
    [EX_NONE] = { "", "" },
    [EX_HUB] = { "hub", "hubs are never offered" },
    [EX_INTERNAL_RADIO] = { "internal-radio", "the PS5's own Bluetooth radio" },
    [EX_BT_DRIVER] = { "bt-driver", "the PS5's Bluetooth driver owns it" },
    [EX_SONY_HID] = { "sony-hid", "Sony input device used by the console" },
    [EX_SONY_ACCESSORY] = { "sony-accessory-driver", "Sony system accessory" },
    [EX_NO_PERM] = { "no-perm-quirk", "the system refuses user access to it" },
    [EX_PS5_UPLINK] = { "ps5-uplink", "the PS5's own network goes through this adapter" },
    [EX_NO_RADIO] = { "radio-not-identified",
                      "the PS5's own Bluetooth radio was not identified, so nothing is offered" },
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

static bool radio_model(const struct usb_dev_info *d) { return d->vid == RADIO_VENDOR && d->pid == RADIO_PRODUCT; }

bool excl_identifies_radio(const struct usb_dev_info *d) { return radio_model(d) && !strcmp(d->slot, RADIO_SLOT); }

bool excl_is_internal_radio(const struct usb_dev_info *d, bool ps5_radio)
{
    /* The same model elsewhere cannot be told apart from it, and whatever answers on its port may be the radio
     * under another identity. */
    return radio_model(d) || (ps5_radio && !strcmp(d->slot, RADIO_SLOT));
}

bool excl_uplink_fallback(const struct usb_dev_info *d, const struct excl_live_if *live, unsigned n)
{
    for (unsigned k = 0; k < d->nifaces; k++) {
        if (!driver_is(d->iface[k].driver, "ure")) continue;
        for (unsigned i = 0; i < n; i++) {
            if (!strcmp(live[i].unit, d->iface[k].driver)) return true;
            if (!live[i].unit[0]) return true;
        }
    }
    return false;
}

static enum excl_id hard_exclusion(const struct usb_dev_info *d, const struct excl_env *env)
{
    /* Device index 1 is the root hub. The bus address is no substitute: xhci hands address 1 to real devices. */
    if (d->cls == 9 || d->index == 1) return EX_HUB;
    if (excl_is_internal_radio(d, env->ps5_radio)) return EX_INTERNAL_RADIO;
    if (any_driver_prefix(d, "bt")) return EX_BT_DRIVER;
    if (d->vid == SONY_VENDOR && has_class(d, 3)) return EX_SONY_HID;
    if (sony_accessory(d)) return EX_SONY_ACCESSORY;
    if (d->noperm) return EX_NO_PERM;
    if (d->uplink) return EX_PS5_UPLINK;
    if (env->ps5_radio && !env->radio_seen) return EX_NO_RADIO;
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
