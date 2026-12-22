/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The PS5's usb(4). A claim is recorded for this process in an eight-entry kernel table; USB_IFACE_DRIVER_ATTACH
 * releases it, and the kernel releases every claim of a process that exits (plan 2.4).
 *
 * Never issued: USB_SET_PORT_ENABLE/DISABLE, USB_SET_POWER_MODE, USB_SET_TEMPLATE, USB_DEV_QUIRK_ADD/REMOVE,
 * USB_DEVICEENUMERATE, USB_SETDEBUG, and nothing on /dev/usbc, /dev/bt or /dev/hid.
 */
#include "sony.h"
#include "ugen.h"

#include <errno.h>
#include <sys/ioctl.h>

#define USB_IFACE_DRIVER_ATTACH _IOW('U', 128, int)

/* The numbers libSceUsbd.sprx (10.60) passes to ioctl(), with the text offset of each use. */
_Static_assert(USB_IFACE_DRIVER_DETACH == 0x8004557d, "libSceUsbd 0x946e");
_Static_assert(USB_IFACE_DRIVER_ATTACH == 0x80045580, "libSceUsbd 0x94be");
_Static_assert(USB_GET_IFACE_DRIVER == 0xc0205579, "libSceUsbd 0x8d38");
_Static_assert(USB_GET_DEV_PORT_PATH == 0x40235586, "libSceUsbd 0x8c22");
_Static_assert(USB_GET_PLUGTIME == 0x4004557e, "libSceUsbd 0x8aeb");
_Static_assert(USB_GET_DEVICE_DESC == 0x40125569, "libSceUsbd 0x8b11");
_Static_assert(USB_GET_FULL_DESC == 0xc020556d, "libSceUsbd 0x95b9");
_Static_assert(USB_DO_REQUEST == 0xc018556f, "libSceUsbd 0x9546");
_Static_assert(USB_DEV_QUIRK_GET == 0xc0405100, "libSceUsbd 0x8dbb");
_Static_assert(USB_FS_START == 0x800155c0, "libSceUsbd 0xa007");
_Static_assert(USB_FS_STOP == 0x800155c1, "libSceUsbd 0x9dc4");
_Static_assert(USB_FS_COMPLETE == 0x400155c2, "libSceUsbd 0x976f");
_Static_assert(USB_FS_INIT == 0x801055c3, "libSceUsbd 0x9325");
_Static_assert(USB_FS_UNINIT == 0x800155c4, "libSceUsbd 0x93eb");
_Static_assert(USB_FS_OPEN == 0xc01055c5, "libSceUsbd 0x9efd");
_Static_assert(USB_FS_CLOSE == 0x800155c6, "libSceUsbd 0x9e74");
_Static_assert(USB_FS_CLEAR_STALL_SYNC == 0x800155c7, "libSceUsbd 0x9e14");
/* In the kernel's switch (usb_fifo_ioctl 0xba49d0) but not used by the library: unproven until run. */
_Static_assert(USB_SET_CONFIG == 0x80045565, "kernel 0xba52b3");
_Static_assert(USB_SET_ALTINTERFACE == 0xc0025567, "kernel switch");
_Static_assert(USB_GET_ALTINTERFACE == 0xc0025566, "kernel 0xba4e01");
_Static_assert(sizeof(struct usb_fs_endpoint) == 40, "kernel FS stride");

static int attach(int fd, int iface) { return ioctl(fd, USB_IFACE_DRIVER_ATTACH, &iface) ? -errno : 0; }

struct backend *sony_backend_new(void)
{
    static const struct ugen_flavor flavor = { .name = "sony", .fail_closed_bus = true, .attach = attach };
    return ugen_backend_new(&flavor);
}
