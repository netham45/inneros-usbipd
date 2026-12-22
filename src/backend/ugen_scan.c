/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Enumeration. Reads only: GET ioctls on the device nodes and /dev/usbctl, sysctls and the mount table. */
#include "ugen.h"
#include "usbip.h"
#include "util.h"

#include <sys/param.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/sysctl.h>

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define QUIRK_MAX_INDEX (1024 * 8)
#define NOPERM_MAX 32

static struct {
    uint16_t vid, pid, lo, hi;
} noperm[NOPERM_MAX];
static unsigned nnoperm;
static bool uplink_fresh; /* one look at the default route serves every device of a scan */

void ugen_node_path(const struct ub_node *node, char *out, size_t size)
{
    snprintf(out, size, "/dev/usb/%u.%u.0", node->bus, node->index);
}

int ugen_list(struct ub_node *out, unsigned max)
{
    uplink_fresh = false;
    DIR *dir = opendir("/dev/usb");
    if (!dir) return -errno;
    unsigned n = 0;
    struct dirent *e;
    while (n < max && (e = readdir(dir))) {
        unsigned bus, index, ep;
        char extra;
        if (sscanf(e->d_name, "%u.%u.%u%c", &bus, &index, &ep, &extra) != 3 || ep || bus > 255 || index > 255)
            continue;
        out[n++] = (struct ub_node){ (uint8_t)bus, (uint8_t)index };
    }
    closedir(dir);
    return (int)n;
}

int ugen_iface_driver(int fd, unsigned iface, char *out, size_t size, char *raw, size_t rawsize)
{
    char text[UGEN_DRIVER_LEN] = { 0 };
    struct usb_gen_descriptor d;
    memset(&d, 0, sizeof(d));
    d.ugd_data = text;
    d.ugd_maxlen = sizeof(text);
    d.ugd_iface_index = (uint8_t)iface;
    out[0] = 0;
    if (ioctl(fd, USB_GET_IFACE_DRIVER, &d)) return -errno;
    text[sizeof(text) - 1] = 0;
    if (raw) snprintf(raw, rawsize, "%s", text);
    snprintf(out, size, "%.*s", (int)strcspn(text, ":"), text);
    return 0;
}

/* The descriptor of the current configuration, from the host's copy: no bus traffic. */
static int current_config(int fd, struct usb_dev_info *info)
{
    uint8_t head[9];
    struct usb_gen_descriptor d;
    memset(&d, 0, sizeof(d));
    d.ugd_data = head;
    d.ugd_maxlen = sizeof(head);
    d.ugd_config_index = 0xff; /* USB_UNCONFIG_INDEX: the current one */
    if (ioctl(fd, USB_GET_FULL_DESC, &d)) return -errno;
    size_t total = (size_t)(head[2] | head[3] << 8);
    if (d.ugd_actlen < sizeof(head) || total < sizeof(head)) return -EIO;
    uint8_t *all = malloc(total);
    if (!all) return -ENOMEM;
    d.ugd_data = all;
    d.ugd_maxlen = (uint16_t)total;
    int rc = ioctl(fd, USB_GET_FULL_DESC, &d) ? -errno : 0;
    if (!rc && usb_info_set_config(info, all, d.ugd_actlen)) rc = -EIO;
    free(all);
    return rc;
}

static uint8_t wire_speed(uint8_t speed)
{
    switch (speed) {
    case USB_SPEED_LOW: return USBIP_SPEED_LOW;
    case USB_SPEED_FULL: return USBIP_SPEED_FULL;
    case USB_SPEED_SUPER: return USBIP_SPEED_SUPER;
    default: return USBIP_SPEED_HIGH;
    }
}

static void copy_string(char *out, size_t size, const char *in, size_t len)
{
    snprintf(out, size, "%.*s", (int)strnlen(in, len), in);
}

int ugen_probe_fd(int fd, struct usb_dev_info *info, struct ugen_diag *diag)
{
    struct ugen_diag local;
    if (!diag) diag = &local;
    struct ugen_device_info di;
    memset(&di, 0, sizeof(di));
    if (ioctl(fd, UGEN_GET_DEVICEINFO, &di)) return -(diag->deviceinfo_errno = errno);
    const struct usb_device_info *u = &di.std;
    info->bus = u->udi_bus;
    info->index = u->udi_index;
    info->addr = u->udi_addr;
    info->speed = wire_speed(u->udi_speed);
    info->vid = u->udi_vendorNo;
    info->pid = u->udi_productNo;
    info->bcd = u->udi_releaseNo;
    info->cls = u->udi_class;
    info->subcls = u->udi_subclass;
    info->proto = u->udi_protocol;
    copy_string(info->vendor, sizeof(info->vendor), u->udi_vendor, sizeof(u->udi_vendor));
    copy_string(info->product, sizeof(info->product), u->udi_product, sizeof(u->udi_product));
    copy_string(info->serial, sizeof(info->serial), u->udi_serial, sizeof(u->udi_serial));

    struct usb_device_port_path path;
    memset(&path, 0, sizeof(path));
    if (ioctl(fd, USB_GET_DEV_PORT_PATH, &path)) return -(diag->portpath_errno = errno);
    size_t n = (size_t)snprintf(info->slot, sizeof(info->slot), "%u-", path.udp_bus);
    if (!path.udp_port_level) snprintf(info->slot + n, sizeof(info->slot) - n, "0"); /* a root hub */
    for (unsigned i = 0; i < path.udp_port_level && i < USB_DEVICE_PORT_PATH_MAX && n < sizeof(info->slot); i++)
        n += (size_t)snprintf(info->slot + n, sizeof(info->slot) - n, "%s%u", i ? "." : "", path.udp_port_no[i]);

    uint32_t plugtime = 0;
    if (ioctl(fd, USB_GET_PLUGTIME, &plugtime)) {
        diag->plugtime_errno = errno;
        if (errno != EPERM) return -errno;
        info->noperm = true; /* the answer the system gives for UQ_LIBUSBD_NO_PERM */
    }
    info->plugtime = plugtime;

    struct usb_device_descriptor dd;
    memset(&dd, 0, sizeof(dd));
    if (ioctl(fd, USB_GET_DEVICE_DESC, &dd)) return -(diag->devdesc_errno = errno);
    _Static_assert(sizeof(dd) == USB_DEVICE_DESC_LEN, "device descriptor");
    memcpy(info->device_desc, &dd, sizeof(dd));
    info->num_configs = dd.bNumConfigurations;

    int rc = current_config(fd, info);
    if (rc) {
        diag->fulldesc_errno = -rc;
        if (rc != -ENXIO) return rc; /* ENXIO: unconfigured */
    }
    for (unsigned i = 0; i < info->nifaces; i++) {
        rc = ugen_iface_driver(fd, i, info->iface[i].driver, sizeof(info->iface[i].driver), diag->driver[i],
                               UGEN_DRIVER_LEN);
        if (rc) {
            diag->driver_errno[i] = -rc;
            return rc;
        }
    }
    return 0;
}

/* ---- around the device ----------------------------------------------------------------------------------- */

static int read_sysctl(const char *name, char *out, size_t size)
{
    size_t len = size - 1;
    out[0] = 0;
    if (sysctlbyname(name, out, &len, NULL, 0)) return errno;
    out[len] = 0;
    return 0;
}

/* "xhci0" -> "xhci", 0 */
static bool split_unit(const char *name, char *driver, size_t size, unsigned *unit)
{
    size_t n = strlen(name);
    while (n && name[n - 1] >= '0' && name[n - 1] <= '9')
        n--;
    if (!n || !name[n] || n >= size) return false;
    memcpy(driver, name, n);
    driver[n] = 0;
    *unit = (unsigned)strtoul(name + n, NULL, 10);
    return true;
}

static bool hex_after(const char *s, const char *key, uint16_t *out)
{
    const char *p = strstr(s, key);
    if (!p) return false;
    *out = (uint16_t)strtoul(p + strlen(key), NULL, 16);
    return true;
}

void ugen_controller(uint8_t bus, struct ugen_controller *c)
{
    memset(c, 0, sizeof(*c));
    char name[96], driver[32];
    unsigned unit;
    snprintf(name, sizeof(name), "dev.usbus.%u.%%parent", bus);
    c->parent_errno = read_sysctl(name, c->parent, sizeof(c->parent));
    if (c->parent_errno || !split_unit(c->parent, driver, sizeof(driver), &unit)) return;
    snprintf(name, sizeof(name), "dev.%s.%u.%%pnpinfo", driver, unit);
    c->pnpinfo_errno = read_sysctl(name, c->pnpinfo, sizeof(c->pnpinfo));
    snprintf(name, sizeof(name), "dev.%s.%u.%%desc", driver, unit);
    read_sysctl(name, c->desc, sizeof(c->desc));
    /* "vendor=0x104d device=0x9108 ..."; subvendor= follows and must not be what matches. */
    c->known = hex_after(c->pnpinfo, "vendor=", &c->vendor) && hex_after(c->pnpinfo, "device=", &c->device);
    if (!c->known && strstr(c->desc, "Salina")) {
        c->known = true;
        c->vendor = 0x104d;
        c->device = 0x9108;
    } else if (!c->known && strstr(c->desc, "Oberon")) {
        c->known = true;
        c->vendor = 0x1022;
        c->device = 0x13dd;
    }
}

/* The driver unit behind a network interface: USB Ethernet drivers name theirs ue<N>. */
static void interface_driver(const char *ifname, char *out, size_t size)
{
    char base[32], name[64];
    unsigned unit;
    snprintf(out, size, "%s", ifname);
    if (!split_unit(ifname, base, sizeof(base), &unit) || strcmp(base, "ue")) return;
    char parent[32];
    snprintf(name, sizeof(name), "net.ue.%u.%%parent", unit);
    if (!read_sysctl(name, parent, sizeof(parent)) && parent[0]) snprintf(out, size, "%s", parent);
}

static int unit_location(const char *unit_name, char *out, size_t size)
{
    char driver[32], name[96];
    unsigned unit;
    out[0] = 0;
    if (!split_unit(unit_name, driver, sizeof(driver), &unit)) return EINVAL;
    snprintf(name, sizeof(name), "dev.%s.%u.%%location", driver, unit);
    return read_sysctl(name, out, size);
}

void ugen_uplink(struct ugen_uplink *up)
{
    memset(up, 0, sizeof(*up));
    /* Connecting a datagram socket sends nothing; it only picks the route and the local address. */
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(9) }, local;
    socklen_t len = sizeof(local);
    inet_pton(AF_INET, "192.0.2.1", &to.sin_addr);
    if (fd < 0 || connect(fd, (struct sockaddr *)&to, sizeof(to)) ||
        getsockname(fd, (struct sockaddr *)&local, &len)) {
        up->route_errno = errno;
        if (fd >= 0) close(fd);
        return;
    }
    close(fd);
    struct ifaddrs *all;
    if (getifaddrs(&all)) {
        up->route_errno = errno;
        return;
    }
    for (const struct ifaddrs *i = all; i; i = i->ifa_next) {
        if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET) continue;
        if (((const struct sockaddr_in *)(const void *)i->ifa_addr)->sin_addr.s_addr != local.sin_addr.s_addr)
            continue;
        snprintf(up->ifname, sizeof(up->ifname), "%s", i->ifa_name);
        break;
    }
    freeifaddrs(all);
    if (!up->ifname[0]) return;
    interface_driver(up->ifname, up->driver, sizeof(up->driver));
    up->location_errno = unit_location(up->driver, up->location, sizeof(up->location));
    if (up->location_errno) return;
    up->known = true;
    /* uhub writes the device index (the second number of ugen<bus>.<index>) as "devaddr", not the bus address. */
    unsigned bus, hubaddr, port, devaddr;
    if (sscanf(up->location, "bus=%u hubaddr=%u port=%u devaddr=%u", &bus, &hubaddr, &port, &devaddr) == 4) {
        up->usb = true;
        up->bus = (uint8_t)bus;
        up->index = (uint8_t)devaddr;
    }
}

/* The accepted fallback when the default route cannot be traced: a ure adapter that is up and addressed. */
static bool live_ure(const struct usb_dev_info *info)
{
    struct ifaddrs *all;
    bool live = false;
    if (getifaddrs(&all)) return true;
    for (const struct ifaddrs *i = all; i && !live; i = i->ifa_next) {
        if (!i->ifa_addr || (i->ifa_addr->sa_family != AF_INET && i->ifa_addr->sa_family != AF_INET6)) continue;
        if ((i->ifa_flags & (IFF_UP | IFF_RUNNING)) != (IFF_UP | IFF_RUNNING)) continue;
        char driver[32];
        interface_driver(i->ifa_name, driver, sizeof(driver));
        for (unsigned k = 0; k < info->nifaces; k++)
            if (!strncmp(info->iface[k].driver, "ure", 3) && !strcmp(info->iface[k].driver, driver)) live = true;
    }
    freeifaddrs(all);
    return live;
}

bool ugen_disk_mounted(void)
{
    struct statfs *m;
    int n = getmntinfo(&m, MNT_NOWAIT);
    for (int i = 0; i < n; i++)
        if (!strncmp(m[i].f_mntfromname, "/dev/da", 7) && m[i].f_mntfromname[7] >= '0' && m[i].f_mntfromname[7] <= '9')
            return true;
    return false;
}

int ugen_quirks_load(void)
{
    int fd = open("/dev/usbctl", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -errno;
    nnoperm = 0;
    int index = 0;
    for (; index < QUIRK_MAX_INDEX; index++) {
        struct usb_gen_quirk q;
        memset(&q, 0, sizeof(q));
        q.index = (uint16_t)index;
        if (ioctl(fd, USB_DEV_QUIRK_GET, &q)) {
            if (!index) index = -errno;
            break;
        }
        q.quirkname[sizeof(q.quirkname) - 1] = 0;
        if (strcmp(q.quirkname, "UQ_LIBUSBD_NO_PERM") || nnoperm == NOPERM_MAX) continue;
        noperm[nnoperm].vid = q.vid;
        noperm[nnoperm].pid = q.pid;
        noperm[nnoperm].lo = q.bcdDeviceLow;
        noperm[nnoperm++].hi = q.bcdDeviceHigh;
    }
    close(fd);
    return index;
}

bool ugen_no_perm(uint16_t vid, uint16_t pid, uint16_t bcd)
{
    for (unsigned i = 0; i < nnoperm; i++)
        if (noperm[i].vid == vid && noperm[i].pid == pid && bcd >= noperm[i].lo && bcd <= noperm[i].hi) return true;
    return false;
}

static void around(struct usb_dev_info *info)
{
    struct ugen_controller c;
    ugen_controller(info->bus, &c);
    info->ctrl_known = c.known;
    info->ctrl_vendor = c.vendor;
    info->ctrl_device = c.device;
    if (ugen_no_perm(info->vid, info->pid, info->bcd)) info->noperm = true;
    for (unsigned i = 0; i < info->nifaces; i++)
        if (!strncmp(info->iface[i].driver, "umass", 5)) {
            info->mounted = ugen_disk_mounted();
            break;
        }
    static struct ugen_uplink up;
    if (!uplink_fresh) {
        ugen_uplink(&up);
        uplink_fresh = true;
    }
    info->uplink = up.known ? up.usb && up.bus == info->bus && up.index == info->index : live_ure(info);
}

int ugen_probe(const struct ub_node *node, struct usb_dev_info *info, struct ugen_diag *diag)
{
    char path[64];
    ugen_node_path(node, path, sizeof(path));
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        if (diag) diag->open_errno = errno;
        return -errno;
    }
    int rc = ugen_probe_fd(fd, info, diag);
    close(fd);
    if (!rc) around(info);
    return rc;
}
