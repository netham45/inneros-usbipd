/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * usbipd-list: what the PS5's USB stack shows (plan phase P6). It reads and never claims: the program links
 * enumeration only. The JSON goes to stdout and to the first client that connects to port USBIPD_LIST_PORT
 * within LIST_WAIT_S seconds.
 *
 * The one write is this process's own capability bit 62, and only when a read was refused with EPERM; the
 * devices are then read again and both results are reported.
 */
#include "control.h"
#include "exclude.h"
#include "json.h"
#include "ps5_env.h"
#include "ugen.h"
#include "util.h"

#include <sys/param.h>
#include <sys/mount.h>
#include <sys/socket.h>

#include <arpa/inet.h>
#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define LIST_WAIT_S 90
#define MAX_NODES 64

static void str(struct sbuf *o, const char *key, const char *value)
{
    sb_printf(o, "\"%s\":", key);
    sb_json_string(o, value);
}

/* One line per object, so a truncated capture still parses up to the cut. */
static void device(struct sbuf *o, const struct ub_node *node)
{
    struct usb_dev_info info;
    struct ugen_diag *diag = calloc(1, sizeof(*diag));
    memset(&info, 0, sizeof(info));
    char path[64];
    ugen_node_path(node, path, sizeof(path));
    int rc = diag ? ugen_probe(node, &info, diag) : -ENOMEM;
    sb_puts(o, "{");
    str(o, "node", path);
    sb_printf(o, ",\"result\":%d", rc);
    if (diag)
        sb_printf(o, ",\"errno\":{\"open\":%d,\"deviceinfo\":%d,\"portpath\":%d,\"plugtime\":%d,\"devdesc\":%d,\"fulldesc\":%d}",
                  diag->open_errno, diag->deviceinfo_errno, diag->portpath_errno, diag->plugtime_errno,
                  diag->devdesc_errno, diag->fulldesc_errno);
    if (diag && !diag->open_errno && !diag->deviceinfo_errno) {
        sb_printf(o, ",\"bus\":%u,\"index\":%u,\"addr\":%u,", info.bus, info.index, info.addr);
        str(o, "slot", info.slot);
        sb_printf(o, ",\"vid\":\"%04x\",\"pid\":\"%04x\",\"bcd\":\"%04x\",\"class\":%u,\"subclass\":%u,\"protocol\":%u,",
                  info.vid, info.pid, info.bcd, info.cls, info.subcls, info.proto);
        sb_printf(o, "\"speed\":%u,\"config\":%u,\"nconfigs\":%u,\"plugtime\":%u,", info.speed, info.config_value,
                  info.num_configs, info.plugtime);
        str(o, "vendor", info.vendor);
        sb_puts(o, ",");
        str(o, "product", info.product);
        sb_puts(o, ",");
        str(o, "serial", info.serial);
        if (info.ctrl_known)
            sb_printf(o, ",\"controller\":\"%04x:%04x\"", info.ctrl_vendor, info.ctrl_device);
        else
            sb_puts(o, ",\"controller\":null");
        sb_puts(o, ",\"interfaces\":[");
        for (unsigned i = 0; i < info.nifaces; i++) {
            sb_printf(o, "%s{\"n\":%u,\"class\":%u,\"subclass\":%u,\"protocol\":%u,\"driver_errno\":%d,",
                      i ? "," : "", info.iface[i].number, info.iface[i].cls, info.iface[i].subcls, info.iface[i].proto,
                      diag->driver_errno[i]);
            str(o, "driver", diag->driver[i]);
            sb_puts(o, "}");
        }
        struct excl_env env = { 8, true };
        struct excl_verdict v = exclude_check(&info, &env, false);
        sb_printf(o, "],\"noperm\":%s,\"uplink\":%s,\"mounted\":%s,", info.noperm ? "true" : "false",
                  info.uplink ? "true" : "false", info.mounted ? "true" : "false");
        str(o, "excluded", excl_name(v.hard));
        sb_puts(o, ",");
        str(o, "blocked", excl_name(v.block));
    }
    sb_puts(o, "}");
    usb_info_free(&info);
    free(diag);
}

/* true when a read was refused. */
static bool devices(struct sbuf *o, const struct ub_node *nodes, int n)
{
    size_t from = o->len;
    sb_puts(o, "[\n");
    for (int i = 0; i < n; i++) {
        if (i) sb_puts(o, ",\n");
        device(o, &nodes[i]);
    }
    sb_puts(o, "\n]");
    char want[32];
    snprintf(want, sizeof(want), "\"open\":%d,", EPERM);
    bool refused = o->p && strstr(o->p + from, want);
    snprintf(want, sizeof(want), "\"plugtime\":%d,", EPERM);
    return refused || (o->p && strstr(o->p + from, want));
}

static void controllers(struct sbuf *o, const struct ub_node *nodes, int n)
{
    bool seen[256] = { false };
    bool first = true;
    sb_puts(o, "\"controllers\":[");
    for (int i = 0; i < n; i++) {
        if (seen[nodes[i].bus]) continue;
        seen[nodes[i].bus] = true;
        struct ugen_controller c;
        ugen_controller(nodes[i].bus, &c);
        sb_printf(o, "%s\n{\"bus\":%u,\"parent_errno\":%d,\"pnpinfo_errno\":%d,", first ? "" : ",", nodes[i].bus,
                  c.parent_errno, c.pnpinfo_errno);
        first = false;
        str(o, "parent", c.parent);
        sb_puts(o, ",");
        str(o, "pnpinfo", c.pnpinfo);
        sb_puts(o, ",");
        str(o, "desc", c.desc);
        sb_printf(o, ",\"identified\":%s}", c.known ? "true" : "false");
    }
    sb_puts(o, "],\n");
}

static void network(struct sbuf *o)
{
    struct ugen_uplink up;
    ugen_uplink(&up);
    sb_printf(o, "\"default_route\":{\"route_errno\":%d,\"location_errno\":%d,\"known\":%s,\"usb\":%s,", up.route_errno,
              up.location_errno, up.known ? "true" : "false", up.usb ? "true" : "false");
    str(o, "ifname", up.ifname);
    sb_puts(o, ",");
    str(o, "driver", up.driver);
    sb_puts(o, ",");
    str(o, "location", up.location);
    sb_puts(o, "},\n\"interfaces\":[");
    struct ifaddrs *all;
    if (!getifaddrs(&all)) {
        bool first = true;
        for (const struct ifaddrs *i = all; i; i = i->ifa_next) {
            if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET) continue;
            sb_puts(o, first ? "{" : ",{");
            first = false;
            str(o, "name", i->ifa_name);
            sb_printf(o, ",\"up\":%s,\"running\":%s}", i->ifa_flags & IFF_UP ? "true" : "false",
                      i->ifa_flags & IFF_RUNNING ? "true" : "false");
        }
        freeifaddrs(all);
    }
    sb_puts(o, "],\n");
}

static void mounts(struct sbuf *o)
{
    struct statfs *m;
    int n = getmntinfo(&m, MNT_NOWAIT);
    sb_puts(o, "\"disk_mounts\":[");
    bool first = true;
    for (int i = 0; i < n; i++) {
        if (strncmp(m[i].f_mntfromname, "/dev/da", 7)) continue;
        sb_puts(o, first ? "{" : ",{");
        first = false;
        str(o, "from", m[i].f_mntfromname);
        sb_puts(o, ",");
        str(o, "on", m[i].f_mntonname);
        sb_puts(o, "}");
    }
    sb_puts(o, "],\n");
}

static void report(struct sbuf *o)
{
    struct ub_node nodes[MAX_NODES];
    int n = ugen_list(nodes, MAX_NODES);
    uint32_t fw = ps5_firmware();
    bool had_cap = ps5_has_cap62();
    int quirks = ugen_quirks_load();
    sb_printf(o, "{\"tool\":\"usbipd-list\",\"version\":\"%s\",\"firmware\":\"%x.%02x\",\n", USBIPD_VERSION, fw >> 24,
              (fw >> 16) & 0xff);
    sb_printf(o, "\"cap62_at_start\":%s,\"quirk_entries\":%d,\"list_result\":%d,\n", had_cap ? "true" : "false",
              quirks, n);
    if (n < 0) n = 0;
    controllers(o, nodes, n);
    network(o);
    mounts(o);
    sb_puts(o, "\"devices\":");
    if (devices(o, nodes, n) && !had_cap) {
        int rc = ps5_set_cap62();
        sb_printf(o, ",\n\"cap62_set\":%s,\n\"devices_with_cap62\":", rc ? "false" : "true");
        if (rc)
            sb_puts(o, "null");
        else
            devices(o, nodes, n);
    }
    sb_puts(o, ",\n\"done\":true}\n");
}

static void serve(const struct sbuf *o)
{
    int s = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(USBIPD_LIST_PORT) };
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (s < 0 || setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) ||
        bind(s, (struct sockaddr *)&a, sizeof(a)) || listen(s, 1)) {
        logmsg("cannot listen on %u: %s", USBIPD_LIST_PORT, strerror(errno));
        if (s >= 0) close(s);
        return;
    }
    struct pollfd p = { .fd = s, .events = POLLIN };
    if (poll(&p, 1, LIST_WAIT_S * 1000) == 1) {
        int c = accept(s, NULL, NULL);
        for (size_t off = 0; c >= 0 && off < o->len;) {
            ssize_t n = send(c, o->p + off, o->len - off, 0);
            if (n <= 0) break;
            off += (size_t)n;
        }
        if (c >= 0) close(c);
    }
    close(s);
}

int main(void)
{
    struct sbuf o = { 0 };
    report(&o);
    if (o.failed) {
        logmsg("out of memory");
        return 1;
    }
    fputs(o.p, stdout);
    fflush(stdout);
    serve(&o);
    sb_free(&o);
    return 0;
}
