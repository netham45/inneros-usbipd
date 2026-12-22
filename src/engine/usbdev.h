/* SPDX-License-Identifier: GPL-3.0-or-later */
/* What the engine knows about one USB device, independent of the backend that found it. */
#ifndef USBIPD_USBDEV_H
#define USBIPD_USBDEV_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define USB_MAX_IFACES 32
#define USB_MAX_ALTS 96
#define USB_MAX_EPS 192
#define USB_DEVICE_DESC_LEN 18
#define USB_SLOT_LEN 32

struct usb_iface_info {
    uint8_t number, cls, subcls, proto; /* of alternate setting 0 */
    char driver[24];                    /* host driver unit name ("umass0"), "" if none */
};

struct usb_dev_info {
    uint8_t bus, index, addr;
    uint8_t speed;                      /* USBIP_SPEED_* */
    char slot[USB_SLOT_LEN];            /* "<bus>-<port path>", also the USB/IP busid */
    uint32_t plugtime;                  /* distinguishes two devices seen on one bus/index */
    bool noperm;                        /* UQ_LIBUSBD_NO_PERM */
    uint16_t vid, pid, bcd;
    uint8_t cls, subcls, proto;
    uint8_t config_value, num_configs;
    char vendor[128], product[128], serial[64];
    uint8_t device_desc[USB_DEVICE_DESC_LEN];
    uint8_t *config;                    /* active configuration descriptor; NULL when unconfigured */
    uint32_t config_len;
    unsigned nifaces;                   /* indexes are the host's interface indexes */
    struct usb_iface_info iface[USB_MAX_IFACES];
    bool ctrl_known;                    /* PCI ids of the bus's host controller */
    uint16_t ctrl_vendor, ctrl_device;
    bool uplink;                        /* carries the host's default route */
    bool mounted;                       /* a filesystem on this mass-storage device is mounted */
};

struct usb_ep_desc {
    uint8_t addr, attr, interval;
    uint16_t mps;          /* wMaxPacketSize */
    uint32_t max_packet;   /* most bytes one isochronous packet can carry */
};

struct usb_alt {
    uint8_t iface_index, number, alt, cls, subcls, proto;
    uint16_t first_ep, num_eps;
};

struct usb_config {
    uint8_t value;
    unsigned nifaces, nalts, neps;
    struct usb_alt alt[USB_MAX_ALTS];
    struct usb_ep_desc ep[USB_MAX_EPS];
};

/* 0, or -1 for a descriptor that is not a configuration or exceeds the limits above. */
int usb_config_parse(const uint8_t *d, size_t len, struct usb_config *out);
int usb_config_iface_index(const struct usb_config *cfg, uint8_t number);
const struct usb_alt *usb_config_alt(const struct usb_config *cfg, unsigned iface_index, uint8_t alt);
/* The endpoint with this address among the current alternate settings. */
const struct usb_ep_desc *usb_config_ep(const struct usb_config *cfg, const uint8_t alt[USB_MAX_IFACES],
                                        uint8_t addr);
/* Copy a configuration descriptor into info and derive its interface list (drivers are left empty). */
int usb_info_set_config(struct usb_dev_info *info, const uint8_t *d, size_t len);
void usb_info_free(struct usb_dev_info *info);

#endif
