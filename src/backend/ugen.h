/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * FreeBSD usb(4) through /dev/usb/<bus>.<index>.0, shared by stock FreeBSD and the PS5.
 *
 * ugen_scan.c only reads: every ioctl in it is a GET. ugen.c claims devices and moves data. usbipd-list.elf
 * links the first and not the second.
 */
#ifndef USBIPD_UGEN_H
#define USBIPD_UGEN_H

#include "backend.h"

#include <sys/types.h>

#include <dev/usb/usb.h>
#include <dev/usb/usb_ioctl.h>

#ifdef USBIPD_SONY
/* Sony's usb_device_info is FreeBSD's followed by two more words: libSceUsbd uses 0x41785570 (376 bytes) and
 * the 10.60 kernel fills +0x170 and +0x174 (kernel_1060.bin 0xba4b7c). The SDK header's struct is 368. */
struct ugen_device_info {
    struct usb_device_info std;
    uint32_t sce_extra[2];
};
#define UGEN_GET_DEVICEINFO _IOR('U', 112, struct ugen_device_info)
_Static_assert(UGEN_GET_DEVICEINFO == 0x41785570, "libSceUsbd USB_GET_DEVICEINFO");
#else
struct ugen_device_info {
    struct usb_device_info std;
};
#define UGEN_GET_DEVICEINFO USB_GET_DEVICEINFO
#endif

#define UGEN_DRIVER_LEN 128

/* What each read returned, for usbipd-list. */
struct ugen_diag {
    int open_errno, deviceinfo_errno, portpath_errno, plugtime_errno, devdesc_errno, fulldesc_errno;
    char driver[USB_MAX_IFACES][UGEN_DRIVER_LEN]; /* as returned: "<unit>: <description>" */
    int driver_errno[USB_MAX_IFACES];
};

struct ugen_controller {
    int parent_errno, pnpinfo_errno;
    char parent[32];       /* "xhci0" */
    char pnpinfo[256], desc[128];
    bool known;
    uint16_t vendor, device;
};

struct ugen_uplink {
    char ifname[32], driver[32], location[256];
    int route_errno, location_errno;
    bool known;            /* whether the default route's adapter could be determined */
    bool usb;              /* and it is a USB device at bus/index */
    uint8_t bus, index;
};

void ugen_node_path(const struct ub_node *node, char *out, size_t size);
int ugen_list(struct ub_node *out, unsigned max);
/* Every GET on an open node. 0 or a negated errno. diag may be NULL. */
int ugen_probe_fd(int fd, struct usb_dev_info *info, struct ugen_diag *diag);
/* Open read-only, probe, and add what the system knows around the device. */
int ugen_probe(const struct ub_node *node, struct usb_dev_info *info, struct ugen_diag *diag);
/* The interface's driver unit ("umass0"), "" without one. 0 or a negated errno. */
int ugen_iface_driver(int fd, unsigned iface, char *out, size_t size, char *raw, size_t rawsize);
void ugen_controller(uint8_t bus, struct ugen_controller *out);
void ugen_uplink(struct ugen_uplink *out);
bool ugen_disk_mounted(void);
/* Read the quirk table for UQ_LIBUSBD_NO_PERM entries. Returns entries read, or a negated errno. */
int ugen_quirks_load(void);
bool ugen_no_perm(uint16_t vid, uint16_t pid, uint16_t bcd);

/* ---- the claiming backend (ugen.c) ----------------------------------------------------------------------- */

struct ugen_flavor {
    const char *name;
    bool fail_closed_bus;
    /* Sony's release of a claimed interface (0 or a negated errno); NULL on stock FreeBSD, where a claim ends
     * with a new configuration. */
    int (*attach)(int fd, int iface);
};

struct backend *ugen_backend_new(const struct ugen_flavor *flavor);

#endif
