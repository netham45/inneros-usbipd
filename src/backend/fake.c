/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "fake.h"
#include "json.h"
#include "usbip.h"
#include "util.h"

#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define FAKE_MAX 32
#define DISK_BLOCKS 8192u
#define BLOCK 512u
#define LOOP_SIZE (1u << 18)
#define KEY_MS 500
#define ISO_MS 2

enum kind { K_GENERIC, K_KEYBOARD, K_STORAGE, K_TEST };
enum bot_state { ST_CBW, ST_DATA_IN, ST_DATA_OUT, ST_CSW };

struct fdev {
    bool used, present, claimed;
    bool mounted, uplink, noperm, claim_fail, reattach;
    enum kind kind;
    uint32_t plugtime;
    struct usb_dev_info info; /* drivers included; config points at cfg */
    uint8_t cfg[256];
    uint16_t cfg_len;
    uint8_t *disk;
};

struct fslot {
    bool open, done;
    uint8_t ep;
    uint32_t bufsize, frames;
    struct ub_xfer *x;
    uint64_t due, order;
};

struct fhandle {
    struct fake *f;
    struct fdev *d;
    uint32_t plugtime;
    struct fslot s[UB_MAX_SLOTS];
    uint64_t order;
    uint8_t config;
    uint8_t alt[USB_MAX_IFACES];
    uint8_t halted[32];
    bool key_down;
    /* mass storage */
    enum bot_state st;
    uint32_t tag, expect, left;
    uint8_t status, sense_key, asc;
    const uint8_t *data_in;
    uint8_t *data_out;
    uint8_t resp[64];
    /* test device */
    uint8_t loop[LOOP_SIZE];
    uint32_t loop_head, loop_len;
    uint8_t store[4096];
    uint16_t store_len;
};

struct fake {
    struct backend be;
    pthread_mutex_t lock;
    char *path;
    struct stat st;
    bool force_reload;
    uint32_t next_plugtime;
    struct fdev dev[FAKE_MAX];
    struct { uint8_t bus; uint16_t vendor, device; } bus[8];
    unsigned nbus;
};

static const uint8_t kbd_report_desc[] = {
    0x05, 0x01, 0x09, 0x06, 0xa1, 0x01, 0x05, 0x07, 0x19, 0xe0, 0x29, 0xe7, 0x15, 0x00, 0x25, 0x01,
    0x75, 0x01, 0x95, 0x08, 0x81, 0x02, 0x95, 0x01, 0x75, 0x08, 0x81, 0x01, 0x95, 0x05, 0x75, 0x01,
    0x05, 0x08, 0x19, 0x01, 0x29, 0x05, 0x91, 0x02, 0x95, 0x01, 0x75, 0x03, 0x91, 0x01, 0x95, 0x06,
    0x75, 0x08, 0x15, 0x00, 0x25, 0x65, 0x05, 0x07, 0x19, 0x00, 0x29, 0x65, 0x81, 0x00, 0xc0
};

static struct fake *fake_of(struct backend *be) { return (struct fake *)be; }

/* ---- descriptors ---------------------------------------------------------------------------------------- */

static void add(struct fdev *d, const uint8_t *p, size_t n)
{
    if (d->cfg_len + n > sizeof(d->cfg)) return;
    memcpy(d->cfg + d->cfg_len, p, n);
    d->cfg_len = (uint16_t)(d->cfg_len + n);
}

static void add_iface(struct fdev *d, uint8_t num, uint8_t alt, uint8_t neps, uint8_t cls, uint8_t sub, uint8_t proto)
{
    uint8_t p[9] = { 9, 4, num, alt, neps, cls, sub, proto, 0 };
    add(d, p, sizeof(p));
}

static void add_ep(struct fdev *d, uint8_t addr, uint8_t attr, uint16_t mps, uint8_t interval)
{
    uint8_t p[7] = { 7, 5, addr, attr, (uint8_t)mps, (uint8_t)(mps >> 8), interval };
    add(d, p, sizeof(p));
}

static void build_config(struct fdev *d, const struct usb_iface_info *ifc, unsigned n)
{
    static const uint8_t head[9] = { 9, 2, 0, 0, 0, 1, 0, 0x80, 50 };
    bool hs = d->info.speed >= USBIP_SPEED_HIGH;
    d->cfg_len = 0;
    add(d, head, sizeof(head));
    switch (d->kind) {
    case K_KEYBOARD: {
        static const uint8_t hid[9] = { 9, 0x21, 0x11, 0x01, 0, 1, 0x22, sizeof(kbd_report_desc), 0 };
        add_iface(d, 0, 0, 1, 3, 1, 1);
        add(d, hid, sizeof(hid));
        add_ep(d, 0x81, 3, 8, hs ? 7 : 10);
        n = 1;
        break;
    }
    case K_STORAGE:
        add_iface(d, 0, 0, 2, 8, 6, 0x50);
        add_ep(d, 0x81, 2, hs ? 512 : 64, 0);
        add_ep(d, 0x02, 2, hs ? 512 : 64, 0);
        n = 1;
        break;
    case K_TEST:
        add_iface(d, 0, 0, 3, 0xff, 0, 0);
        add_ep(d, 0x81, 2, hs ? 512 : 64, 0);
        add_ep(d, 0x02, 2, hs ? 512 : 64, 0);
        add_ep(d, 0x83, 3, 16, hs ? 4 : 1);
        add_iface(d, 1, 0, 0, 0xff, 1, 0);
        add_iface(d, 1, 1, 2, 0xff, 1, 0);
        add_ep(d, 0x84, 5, 200, 1);
        add_ep(d, 0x05, 9, 200, 1);
        n = 2;
        break;
    case K_GENERIC:
        for (unsigned i = 0; i < n; i++)
            add_iface(d, (uint8_t)i, 0, 0, ifc[i].cls, ifc[i].subcls, ifc[i].proto);
        break;
    }
    d->cfg[2] = (uint8_t)d->cfg_len;
    d->cfg[3] = (uint8_t)(d->cfg_len >> 8);
    d->cfg[4] = (uint8_t)n;
}

static void build_device_desc(struct usb_dev_info *i)
{
    uint8_t *p = i->device_desc;
    memset(p, 0, USB_DEVICE_DESC_LEN);
    p[0] = 18;
    p[1] = 1;
    p[3] = i->speed >= USBIP_SPEED_SUPER ? 3 : 2;
    p[4] = i->cls;
    p[5] = i->subcls;
    p[6] = i->proto;
    p[7] = i->speed == USBIP_SPEED_LOW ? 8 : i->speed >= USBIP_SPEED_SUPER ? 9 : 64;
    p[8] = (uint8_t)i->vid;
    p[9] = (uint8_t)(i->vid >> 8);
    p[10] = (uint8_t)i->pid;
    p[11] = (uint8_t)(i->pid >> 8);
    p[12] = (uint8_t)i->bcd;
    p[13] = (uint8_t)(i->bcd >> 8);
    p[14] = i->vendor[0] ? 1 : 0;
    p[15] = i->product[0] ? 2 : 0;
    p[16] = i->serial[0] ? 3 : 0;
    p[17] = 1;
}

/* ---- the bus description -------------------------------------------------------------------------------- */

struct spec {
    char slot[USB_SLOT_LEN], vendor[128], product[128], serial[64];
    uint16_t vid, pid, bcd;
    uint8_t cls, subcls, proto, speed;
    enum kind kind;
    bool mounted, uplink, noperm, claim_fail, reattach;
    unsigned nifaces;
    struct usb_iface_info iface[8];
};

static const struct spec builtin[] = {
    { "1-1", "InnerOS", "Fake Keyboard", "KBD0001", 0x1209, 0x0001, 0x100, 0, 0, 0, USBIP_SPEED_LOW, K_KEYBOARD,
      0, 0, 0, 0, 0, 1, { { 0, 3, 1, 1, "usb_hid0" } } },
    { "1-2", "InnerOS", "Fake Disk", "MSD0001", 0x1209, 0x0002, 0x100, 0, 0, 0, USBIP_SPEED_HIGH, K_STORAGE,
      0, 0, 0, 0, 0, 1, { { 0, 8, 6, 0x50, "umass0" } } },
    { "2-3", "InnerOS", "Fake Hub", "", 0x1209, 0x0009, 0x100, 9, 0, 0, USBIP_SPEED_HIGH, K_GENERIC,
      0, 0, 0, 0, 0, 1, { { 0, 9, 0, 0, "uhub1" } } },
    { "2-3.1", "InnerOS", "Fake Test Device", "TEST0001", 0x1209, 0x0003, 0x100, 0, 0, 0, USBIP_SPEED_HIGH, K_TEST,
      0, 0, 0, 0, 0, 2, { { 0, 0xff, 0, 0, "" }, { 1, 0xff, 1, 0, "" } } },
    { "1-4", "Sony Interactive Entertainment", "DualSense Wireless Controller", "", 0x054c, 0x0ce6, 0x100, 0, 0, 0,
      USBIP_SPEED_HIGH, K_GENERIC, 0, 0, 0, 0, 0, 1, { { 0, 3, 0, 0, "usb_hid1" } } },
    { "0-1", "MediaTek", "Fake Internal Radio", "", 0x0e8d, 0x7961, 0x100, 0xe0, 1, 1, USBIP_SPEED_HIGH, K_GENERIC,
      0, 0, 0, 0, 0, 1, { { 0, 0xe0, 1, 1, "btts0" } } },
};

static void set_bus(struct fake *f, uint8_t bus, uint16_t vendor, uint16_t device)
{
    for (unsigned i = 0; i < f->nbus; i++) {
        if (f->bus[i].bus != bus) continue;
        f->bus[i].vendor = vendor;
        f->bus[i].device = device;
        return;
    }
    if (f->nbus < ARRAY_SIZE(f->bus)) {
        f->bus[f->nbus].bus = bus;
        f->bus[f->nbus].vendor = vendor;
        f->bus[f->nbus++].device = device;
    }
}

static void apply_spec(struct fake *f, const struct spec *s, bool seen[FAKE_MAX])
{
    struct fdev *d = NULL;
    unsigned index = 2; /* 1 is the root hub */
    uint8_t bus = (uint8_t)strtoul(s->slot, NULL, 10);
    for (unsigned i = 0; i < FAKE_MAX; i++) {
        if (f->dev[i].used && !strcmp(f->dev[i].info.slot, s->slot)) d = &f->dev[i];
    }
    if (!d) {
        for (unsigned i = 0; i < FAKE_MAX; i++) {
            if (f->dev[i].used && f->dev[i].info.bus == bus) index++;
        }
        for (unsigned i = 0; i < FAKE_MAX && !d; i++)
            if (!f->dev[i].used) d = &f->dev[i];
        if (!d) return;
        d->used = true;
        snprintf(d->info.slot, sizeof(d->info.slot), "%s", s->slot);
        d->info.bus = bus;
        d->info.index = d->info.addr = (uint8_t)index;
    }
    struct usb_dev_info *info = &d->info;
    bool same = d->present && info->vid == s->vid && info->pid == s->pid && !strcmp(info->serial, s->serial) &&
                d->kind == s->kind;
    if (!same) {
        d->plugtime = ++f->next_plugtime;
        d->claimed = false;
        free(d->disk);
        d->disk = NULL;
    }
    seen[d - f->dev] = true;
    d->present = true;
    d->kind = s->kind;
    d->mounted = s->mounted;
    d->uplink = s->uplink;
    d->noperm = s->noperm;
    d->claim_fail = s->claim_fail;
    d->reattach = s->reattach;
    info->plugtime = d->plugtime;
    info->speed = s->speed;
    info->vid = s->vid;
    info->pid = s->pid;
    info->bcd = s->bcd;
    info->cls = s->cls;
    info->subcls = s->subcls;
    info->proto = s->proto;
    info->num_configs = 1;
    snprintf(info->vendor, sizeof(info->vendor), "%s", s->vendor);
    snprintf(info->product, sizeof(info->product), "%s", s->product);
    snprintf(info->serial, sizeof(info->serial), "%s", s->serial);
    build_device_desc(info);
    build_config(d, s->iface, s->nifaces);
    for (unsigned i = 0; i < USB_MAX_IFACES; i++) {
        info->iface[i].driver[0] = 0;
        if (i < s->nifaces) snprintf(info->iface[i].driver, sizeof(info->iface[i].driver), "%s", s->iface[i].driver);
    }
}

static uint32_t json_num(const struct json *o, const char *key, uint32_t def)
{
    long v;
    return json_int(json_get(o, key), &v) ? (uint32_t)v : def;
}

static void json_copy(const struct json *o, const char *key, char *out, size_t size, const char *def)
{
    const char *s = json_string(json_get(o, key));
    snprintf(out, size, "%s", s ? s : def);
}

static bool parse_spec(const struct json *o, struct spec *s)
{
    static const char *const kinds[] = { "generic", "keyboard", "storage", "test" };
    static const struct { const char *name; uint8_t speed; } speeds[] = {
        { "low", USBIP_SPEED_LOW }, { "full", USBIP_SPEED_FULL }, { "high", USBIP_SPEED_HIGH },
        { "super", USBIP_SPEED_SUPER },
    };
    memset(s, 0, sizeof(*s));
    const char *slot = json_string(json_get(o, "slot")), *vid = json_string(json_get(o, "vid"));
    const char *pid = json_string(json_get(o, "pid")), *kind = json_string(json_get(o, "kind"));
    if (!slot || !vid || !pid || strlen(slot) >= sizeof(s->slot) || !strchr(slot, '-')) return false;
    snprintf(s->slot, sizeof(s->slot), "%s", slot);
    s->vid = (uint16_t)strtoul(vid, NULL, 16);
    s->pid = (uint16_t)strtoul(pid, NULL, 16);
    const char *bcd = json_string(json_get(o, "bcd"));
    s->bcd = bcd ? (uint16_t)strtoul(bcd, NULL, 16) : 0x100;
    for (unsigned i = 0; kind && i < ARRAY_SIZE(kinds); i++)
        if (!strcmp(kind, kinds[i])) s->kind = (enum kind)i;
    s->speed = s->kind == K_KEYBOARD ? USBIP_SPEED_LOW : USBIP_SPEED_HIGH;
    const char *speed = json_string(json_get(o, "speed"));
    for (unsigned i = 0; speed && i < ARRAY_SIZE(speeds); i++)
        if (!strcmp(speed, speeds[i].name)) s->speed = speeds[i].speed;
    json_copy(o, "vendor", s->vendor, sizeof(s->vendor), "InnerOS");
    json_copy(o, "product", s->product, sizeof(s->product), "Fake Device");
    json_copy(o, "serial", s->serial, sizeof(s->serial), "");
    s->cls = (uint8_t)json_num(o, "class", 0);
    s->subcls = (uint8_t)json_num(o, "subclass", 0);
    s->proto = (uint8_t)json_num(o, "protocol", 0);
    json_bool(json_get(o, "mounted"), &s->mounted);
    json_bool(json_get(o, "uplink"), &s->uplink);
    json_bool(json_get(o, "noperm"), &s->noperm);
    json_bool(json_get(o, "claim_fail"), &s->claim_fail);
    json_bool(json_get(o, "reattach"), &s->reattach);
    /* The invented kinds have their own interfaces; a description only names their drivers. */
    static const struct usb_iface_info defaults[] = {
        { 0, 0xff, 0, 0, "" }, { 0, 3, 1, 1, "usb_hid0" }, { 0, 8, 6, 0x50, "umass0" }, { 0, 0xff, 0, 0, "" },
    };
    s->iface[0] = defaults[s->kind];
    s->nifaces = s->kind == K_TEST ? 2 : 1;
    if (s->kind == K_TEST) s->iface[1] = (struct usb_iface_info){ 1, 0xff, 1, 0, "" };
    const struct json *ifs = json_get(o, "interfaces");
    if (ifs && ifs->type == JSON_ARR) {
        unsigned n = 0;
        for (const struct json *j = ifs->child; j && n < ARRAY_SIZE(s->iface); j = j->next, n++) {
            s->iface[n].cls = (uint8_t)json_num(j, "class", s->iface[n].cls);
            s->iface[n].subcls = (uint8_t)json_num(j, "subclass", s->iface[n].subcls);
            s->iface[n].proto = (uint8_t)json_num(j, "protocol", s->iface[n].proto);
            json_copy(j, "driver", s->iface[n].driver, sizeof(s->iface[n].driver), "");
        }
        if (s->kind == K_GENERIC) s->nifaces = n;
    }
    return true;
}

static void reload(struct fake *f)
{
    struct json *root = NULL;
    if (f->path) {
        struct stat st;
        if (stat(f->path, &st)) return;
        if (!f->force_reload && st.st_ino == f->st.st_ino && st.st_size == f->st.st_size &&
            st.st_mtim.tv_sec == f->st.st_mtim.tv_sec && st.st_mtim.tv_nsec == f->st.st_mtim.tv_nsec)
            return;
        int err;
        root = json_parse_file(f->path, &err);
        if (!root) {
            logmsg("fake: cannot parse %s", f->path);
            return;
        }
        f->st = st;
    } else if (f->next_plugtime && !f->force_reload) {
        return;
    }
    f->force_reload = false;
    bool seen[FAKE_MAX] = { false };
    f->nbus = 0;
    set_bus(f, 0, 0x104d, 0x9108);
    if (root) {
        const struct json *buses = json_get(root, "buses");
        for (const struct json *j = buses ? buses->child : NULL; j; j = j->next) {
            const char *id = json_string(j);
            char *end;
            if (!id || !j->key) continue;
            unsigned long vendor = strtoul(id, &end, 16);
            unsigned long device = *end == ':' ? strtoul(end + 1, NULL, 16) : 0;
            set_bus(f, (uint8_t)strtoul(j->key, NULL, 10), (uint16_t)vendor, (uint16_t)device);
        }
        const struct json *devs = json_get(root, "devices");
        for (const struct json *j = devs && devs->type == JSON_ARR ? devs->child : NULL; j; j = j->next) {
            struct spec s;
            if (parse_spec(j, &s))
                apply_spec(f, &s, seen);
            else
                logmsg("fake: a device needs slot, vid and pid");
        }
    } else {
        for (unsigned i = 0; i < ARRAY_SIZE(builtin); i++)
            apply_spec(f, &builtin[i], seen);
    }
    for (unsigned i = 0; i < FAKE_MAX; i++) {
        if (f->dev[i].used && !seen[i]) {
            f->dev[i].present = false;
            f->dev[i].claimed = false;
        }
    }
    json_free(root);
}

/* ---- enumeration and claims ----------------------------------------------------------------------------- */

static int fake_list(struct backend *be, struct ub_node *out, unsigned max)
{
    struct fake *f = fake_of(be);
    pthread_mutex_lock(&f->lock);
    reload(f);
    unsigned n = 0;
    for (unsigned i = 0; i < FAKE_MAX && n < max; i++)
        if (f->dev[i].used && f->dev[i].present) out[n++] = (struct ub_node){ f->dev[i].info.bus, f->dev[i].info.index };
    pthread_mutex_unlock(&f->lock);
    return (int)n;
}

static struct fdev *find_dev(struct fake *f, uint8_t bus, uint8_t index)
{
    for (unsigned i = 0; i < FAKE_MAX; i++) {
        struct fdev *d = &f->dev[i];
        if (d->used && d->present && d->info.bus == bus && d->info.index == index) return d;
    }
    return NULL;
}

static int fill_info(struct fake *f, struct fdev *d, struct usb_dev_info *info)
{
    char drivers[USB_MAX_IFACES][24];
    *info = d->info;
    info->config = NULL;
    for (unsigned i = 0; i < USB_MAX_IFACES; i++)
        memcpy(drivers[i], d->info.iface[i].driver, sizeof(drivers[i]));
    if (usb_info_set_config(info, d->cfg, d->cfg_len)) return -EIO;
    for (unsigned i = 0; i < info->nifaces; i++)
        memcpy(info->iface[i].driver, drivers[i], sizeof(drivers[i]));
    info->noperm = d->noperm;
    info->mounted = d->mounted;
    info->uplink = d->uplink;
    info->ctrl_known = true;
    info->ctrl_vendor = 0x1022;
    info->ctrl_device = 0x13ed;
    for (unsigned i = 0; i < f->nbus; i++) {
        if (f->bus[i].bus != info->bus) continue;
        info->ctrl_vendor = f->bus[i].vendor;
        info->ctrl_device = f->bus[i].device;
    }
    return 0;
}

static int fake_probe(struct backend *be, const struct ub_node *node, struct usb_dev_info *info)
{
    struct fake *f = fake_of(be);
    pthread_mutex_lock(&f->lock);
    struct fdev *d = find_dev(f, node->bus, node->index);
    int rc = d ? fill_info(f, d, info) : -ENODEV;
    pthread_mutex_unlock(&f->lock);
    return rc;
}

static void fake_rescan(struct backend *be)
{
    struct fake *f = fake_of(be);
    pthread_mutex_lock(&f->lock);
    f->force_reload = true;
    pthread_mutex_unlock(&f->lock);
}

static int fake_claim(struct backend *be, const struct usb_dev_info *info, void **handle, char *err, size_t errsz)
{
    struct fake *f = fake_of(be);
    struct fhandle *h = calloc(1, sizeof(*h));
    pthread_mutex_lock(&f->lock);
    struct fdev *d = find_dev(f, info->bus, info->index);
    int rc = -1;
    if (!h)
        snprintf(err, errsz, "out of memory");
    else if (!d || d->plugtime != info->plugtime)
        snprintf(err, errsz, "the device went away");
    else if (d->claimed)
        snprintf(err, errsz, "already claimed");
    else if (d->claim_fail)
        snprintf(err, errsz, "a driver stayed on interface 0 (no free claim slot or the driver refused)");
    else if (d->kind == K_STORAGE && !d->disk && !(d->disk = malloc((size_t)DISK_BLOCKS * BLOCK)))
        snprintf(err, errsz, "out of memory");
    else
        rc = 0;
    if (!rc) {
        if (d->disk)
            for (uint32_t b = 0; b < DISK_BLOCKS; b++)
                for (uint32_t i = 0; i < BLOCK; i++)
                    d->disk[b * BLOCK + i] = (uint8_t)(b * 31 + i);
        d->claimed = true;
        h->f = f;
        h->d = d;
        h->plugtime = d->plugtime;
        h->st = ST_CBW;
        h->config = 1;
        *handle = h;
    } else {
        free(h);
    }
    pthread_mutex_unlock(&f->lock);
    return rc ? -EBUSY : 0;
}

static void fake_release(struct backend *be, void *handle)
{
    struct fake *f = fake_of(be);
    struct fhandle *h = handle;
    pthread_mutex_lock(&f->lock);
    if (h->d->plugtime == h->plugtime) h->d->claimed = false;
    pthread_mutex_unlock(&f->lock);
    free(h);
}

static bool gone(const struct fhandle *h) { return !h->d->present || h->d->plugtime != h->plugtime; }

static int fake_present(void *handle)
{
    struct fhandle *h = handle;
    pthread_mutex_lock(&h->f->lock);
    int rc = gone(h) ? -ENODEV : h->d->reattach ? -EBUSY : 0;
    pthread_mutex_unlock(&h->f->lock);
    return rc;
}

static int fake_refresh(void *handle, struct usb_dev_info *info)
{
    struct fhandle *h = handle;
    pthread_mutex_lock(&h->f->lock);
    int rc = gone(h) ? -LX_ENODEV : fill_info(h->f, h->d, info);
    if (!rc) {
        /* Like usb(4), report only what the device itself says. */
        info->config[5] = h->config;
        info->config_value = h->config;
        info->ctrl_known = false;
        info->ctrl_vendor = info->ctrl_device = 0;
        info->noperm = info->uplink = info->mounted = false;
        for (unsigned i = 0; i < info->nifaces; i++)
            info->iface[i].driver[0] = 0;
    }
    pthread_mutex_unlock(&h->f->lock);
    return rc;
}

static int fake_fd(void *handle)
{
    (void)handle;
    return -1;
}

/* ---- mass storage --------------------------------------------------------------------------------------- */

static uint32_t be32(const uint8_t *p) { return be32_get(p); }

static void bot_command(struct fhandle *h, const uint8_t *cbw)
{
    h->tag = (uint32_t)cbw[4] | (uint32_t)cbw[5] << 8 | (uint32_t)cbw[6] << 16 | (uint32_t)cbw[7] << 24;
    h->expect = (uint32_t)cbw[8] | (uint32_t)cbw[9] << 8 | (uint32_t)cbw[10] << 16 | (uint32_t)cbw[11] << 24;
    bool in = cbw[12] & 0x80;
    const uint8_t *cb = cbw + 15;
    uint32_t len = 0;
    uint8_t *r = h->resp;
    memset(r, 0, sizeof(h->resp));
    h->data_in = r;
    h->data_out = NULL;
    h->status = 0;
    bool ok = true;
    switch (cb[0]) {
    case 0x00: case 0x1b: case 0x1e: case 0x35: /* test unit ready, start/stop, prevent removal, sync */
        break;
    case 0x03: /* request sense */
        r[0] = 0x70;
        r[2] = h->sense_key;
        r[7] = 10;
        r[12] = h->asc;
        h->sense_key = h->asc = 0;
        len = 18;
        break;
    case 0x12: /* inquiry */
        r[1] = 0x80;
        r[2] = r[3] = 2;
        r[4] = 31;
        memcpy(r + 8, "InnerOS Fake USB Disk   0001", 28);
        len = 36;
        break;
    case 0x1a: /* mode sense(6) */
        r[0] = 3;
        len = 4;
        break;
    case 0x23: /* read format capacities */
        r[3] = 8;
        be32_put(r + 4, DISK_BLOCKS);
        be32_put(r + 8, 0x02000000u | BLOCK);
        len = 12;
        break;
    case 0x25: /* read capacity(10) */
        be32_put(r, DISK_BLOCKS - 1);
        be32_put(r + 4, BLOCK);
        len = 8;
        break;
    case 0x28: case 0x2a: { /* read(10), write(10) */
        uint32_t lba = be32(cb + 2), count = (uint32_t)cb[7] << 8 | cb[8];
        if (lba > DISK_BLOCKS || count > DISK_BLOCKS - lba) {
            h->sense_key = 5;
            h->asc = 0x21;
            ok = false;
            break;
        }
        len = count * BLOCK;
        if (cb[0] == 0x28)
            h->data_in = h->d->disk + (size_t)lba * BLOCK;
        else
            h->data_out = h->d->disk + (size_t)lba * BLOCK;
        break;
    }
    default:
        h->sense_key = 5;
        h->asc = 0x20;
        ok = false;
        break;
    }
    if (!ok) h->status = 1;
    if (!h->expect) {
        h->st = ST_CSW;
        h->left = 0;
    } else if (in) {
        h->st = ST_DATA_IN;
        h->left = len < h->expect ? len : h->expect;
    } else {
        h->st = ST_DATA_OUT;
        h->left = h->expect;
        if (len < h->expect) h->data_out = NULL;
    }
}

/* Returns true when the transfer on this bulk endpoint can finish now. */
static bool bot_transfer(struct fhandle *h, struct fslot *s)
{
    struct ub_xfer *x = s->x;
    if (!(s->ep & 0x80)) {
        if (h->st == ST_CBW) {
            if (x->length == 31 && !memcmp(x->buf, "USBC", 4)) bot_command(h, x->buf);
            x->actual = x->length;
            return true;
        }
        if (h->st == ST_DATA_OUT) {
            uint32_t n = x->length < h->left ? x->length : h->left;
            if (h->data_out) {
                memcpy(h->data_out, x->buf, n);
                h->data_out += n;
            }
            h->left -= n;
            h->expect -= n;
            if (!h->left) h->st = ST_CSW;
            x->actual = x->length;
            return true;
        }
        return false;
    }
    if (h->st == ST_DATA_IN) {
        uint32_t n = x->length < h->left ? x->length : h->left;
        memcpy(x->buf, h->data_in, n);
        h->data_in += n;
        h->left -= n;
        h->expect -= n;
        x->actual = n;
        if (!h->left) h->st = ST_CSW;
        return true;
    }
    if (h->st == ST_CSW) {
        uint8_t csw[13] = { 'U', 'S', 'B', 'S' };
        for (int i = 0; i < 4; i++) {
            csw[4 + i] = (uint8_t)(h->tag >> (8 * i));
            csw[8 + i] = (uint8_t)(h->expect >> (8 * i));
        }
        csw[12] = h->status;
        x->actual = x->length < sizeof(csw) ? x->length : (uint32_t)sizeof(csw);
        memcpy(x->buf, csw, x->actual);
        h->st = ST_CBW;
        return true;
    }
    return false;
}

/* ---- transfers ------------------------------------------------------------------------------------------ */

static unsigned halt_index(uint8_t ep) { return (ep & 0x0f) | (ep & 0x80 ? 16 : 0); }

static bool test_transfer(struct fhandle *h, struct fslot *s)
{
    struct ub_xfer *x = s->x;
    switch (s->ep) {
    case 0x02:
        if (x->length > LOOP_SIZE - h->loop_len) return false;
        for (uint32_t i = 0; i < x->length; i++)
            h->loop[(h->loop_head + h->loop_len + i) % LOOP_SIZE] = x->buf[i];
        h->loop_len += x->length;
        x->actual = x->length;
        return true;
    case 0x81: {
        if (!h->loop_len) return false;
        uint32_t n = x->length < h->loop_len ? x->length : h->loop_len;
        for (uint32_t i = 0; i < n; i++)
            x->buf[i] = h->loop[(h->loop_head + i) % LOOP_SIZE];
        h->loop_head = (h->loop_head + n) % LOOP_SIZE;
        h->loop_len -= n;
        x->actual = n;
        return true;
    }
    case 0x84:
        x->actual = 0;
        for (uint32_t i = 0; i < x->nframes; i++) {
            uint32_t n = 100 + 50 * (i % 3);
            if (n > x->frame_len[i]) n = x->frame_len[i];
            for (uint32_t j = 0; j < n; j++)
                x->buf[x->frame_off[i] + j] = (uint8_t)(i + j);
            x->frame_len[i] = n;
            x->actual += n;
        }
        return true;
    case 0x05:
        x->actual = x->length;
        return true;
    default: /* the interrupt endpoint never completes */
        return false;
    }
}

static void service(struct fhandle *h)
{
    uint64_t now = now_ms();
    bool progress = true;
    while (progress) {
        progress = false;
        /* The oldest transfer of each endpoint goes first. */
        struct fslot *best = NULL;
        for (unsigned i = 0; i < UB_MAX_SLOTS; i++) {
            struct fslot *s = &h->s[i];
            if (!s->x || s->done || (s->due && s->due > now)) continue;
            bool older = false;
            for (unsigned k = 0; k < UB_MAX_SLOTS && !older; k++) {
                struct fslot *o = &h->s[k];
                older = o->x && !o->done && o->ep == s->ep && o->order < s->order;
            }
            if (older) continue;
            struct ub_xfer *x = s->x;
            bool ok = false;
            if (h->halted[halt_index(s->ep)]) {
                x->status = -LX_EPIPE;
                ok = true;
            } else if (h->d->kind == K_STORAGE) {
                ok = bot_transfer(h, s);
            } else if (h->d->kind == K_TEST) {
                ok = test_transfer(h, s);
            } else if (h->d->kind == K_KEYBOARD && s->due) {
                uint8_t report[8] = { 0 };
                h->key_down = !h->key_down;
                report[0] = h->key_down ? 0x02 : 0;
                x->actual = x->length < 8 ? x->length : 8;
                memcpy(x->buf, report, x->actual);
                ok = true;
            }
            if (ok) {
                s->done = true;
                best = s;
                break;
            }
        }
        if (best) {
            if (best->x->nframes == 1 && !best->x->status) best->x->frame_len[0] = best->x->actual;
            best->order = ++h->order;
            progress = true;
        }
    }
}

static int fake_ep_open(void *handle, unsigned slot, uint8_t ep, uint32_t bufsize, uint32_t frames)
{
    struct fhandle *h = handle;
    pthread_mutex_lock(&h->f->lock);
    h->s[slot] = (struct fslot){ true, false, ep, bufsize, frames, NULL, 0, 0 };
    pthread_mutex_unlock(&h->f->lock);
    return 0;
}

static void fake_ep_close(void *handle, unsigned slot)
{
    struct fhandle *h = handle;
    pthread_mutex_lock(&h->f->lock);
    memset(&h->s[slot], 0, sizeof(h->s[slot]));
    pthread_mutex_unlock(&h->f->lock);
}

static int fake_submit(void *handle, unsigned slot, struct ub_xfer *x)
{
    struct fhandle *h = handle;
    pthread_mutex_lock(&h->f->lock);
    struct fslot *s = &h->s[slot];
    int rc = 0;
    if (gone(h)) {
        rc = -LX_ENODEV;
    } else if (!s->open || s->x || x->length > s->bufsize || x->nframes > s->frames) {
        rc = -LX_EINVAL; /* the engine broke the slot contract */
    } else {
        s->x = x;
        s->done = false;
        s->order = ++h->order;
        s->due = 0;
        if (h->d->kind == K_KEYBOARD)
            s->due = now_ms() + KEY_MS;
        else if (h->d->kind == K_TEST && (s->ep == 0x84 || s->ep == 0x05))
            s->due = now_ms() + ISO_MS;
        service(h);
    }
    pthread_mutex_unlock(&h->f->lock);
    return rc;
}

static void fake_cancel(void *handle, unsigned slot)
{
    struct fhandle *h = handle;
    pthread_mutex_lock(&h->f->lock);
    struct fslot *s = &h->s[slot];
    if (s->x && !s->done) {
        s->x->status = -LX_ECONNRESET;
        s->x->actual = 0;
        s->done = true;
        s->order = ++h->order;
    }
    pthread_mutex_unlock(&h->f->lock);
}

static int fake_reap(void *handle, unsigned *slot)
{
    struct fhandle *h = handle;
    pthread_mutex_lock(&h->f->lock);
    int rc = 0;
    if (gone(h)) {
        rc = -ENODEV;
    } else {
        service(h);
        struct fslot *first = NULL;
        for (unsigned i = 0; i < UB_MAX_SLOTS; i++) {
            struct fslot *s = &h->s[i];
            if (s->x && s->done && (!first || s->order < first->order)) first = s;
        }
        if (first) {
            first->x = NULL;
            first->done = false;
            *slot = (unsigned)(first - h->s);
            rc = 1;
        }
    }
    pthread_mutex_unlock(&h->f->lock);
    return rc;
}

static int fake_next_timeout(void *handle)
{
    struct fhandle *h = handle;
    pthread_mutex_lock(&h->f->lock);
    int best = -1;
    bool is_gone = gone(h);
    if (!is_gone) service(h);
    uint64_t now = now_ms();
    for (unsigned i = 0; i < UB_MAX_SLOTS && best; i++) {
        struct fslot *s = &h->s[i];
        if (!s->x) continue;
        if (s->done || is_gone) {
            best = 0;
        } else if (s->due) {
            /* An overdue transfer that did not complete is waiting on another one. */
            int ms = s->due > now ? (int)(s->due - now) : -1;
            if (ms >= 0 && (best < 0 || ms < best)) best = ms;
        }
    }
    pthread_mutex_unlock(&h->f->lock);
    return best;
}

/* ---- control transfers ---------------------------------------------------------------------------------- */

static uint16_t string_desc(uint8_t *out, const char *s)
{
    size_t n = strlen(s);
    if (n > 126) n = 126;
    out[0] = (uint8_t)(2 + 2 * n);
    out[1] = 3;
    for (size_t i = 0; i < n; i++) {
        out[2 + 2 * i] = (uint8_t)s[i];
        out[3 + 2 * i] = 0;
    }
    return out[0];
}

static int fake_control(void *handle, const uint8_t setup[8], uint8_t *data, uint32_t *actual)
{
    struct fhandle *h = handle;
    uint8_t type = setup[0], req = setup[1];
    uint16_t value = (uint16_t)(setup[2] | setup[3] << 8), index = (uint16_t)(setup[4] | setup[5] << 8);
    uint16_t length = (uint16_t)(setup[6] | setup[7] << 8);
    if (h->d->kind == K_TEST && type == 0x40 && req == 4) usleep(300000);

    pthread_mutex_lock(&h->f->lock);
    struct fdev *d = h->d;
    uint8_t tmp[256];
    const uint8_t *src = tmp;
    int n = -1; /* reply bytes; -1 stalls */
    bool store = false;
    if (gone(h)) {
        pthread_mutex_unlock(&h->f->lock);
        return -LX_ENODEV;
    }
    if (type == 0x80 && req == 6) { /* GET_DESCRIPTOR */
        switch (value >> 8) {
        case 1: src = d->info.device_desc; n = USB_DEVICE_DESC_LEN; break;
        case 2: src = d->cfg; n = d->cfg_len; break;
        case 3:
            if (!(value & 0xff)) {
                static const uint8_t lang[4] = { 4, 3, 9, 4 };
                src = lang;
                n = 4;
            } else {
                const char *s = (value & 0xff) == 1 ? d->info.vendor
                                : (value & 0xff) == 2 ? d->info.product
                                : (value & 0xff) == 3 ? d->info.serial : NULL;
                if (s) n = string_desc(tmp, s);
            }
            break;
        }
    } else if (type == 0x81 && req == 6 && d->kind == K_KEYBOARD && value >> 8 == 0x22) {
        src = kbd_report_desc;
        n = sizeof(kbd_report_desc);
    } else if ((type == 0x80 || type == 0x81 || type == 0x82) && req == 0) { /* GET_STATUS */
        tmp[0] = type == 0x82 ? h->halted[halt_index((uint8_t)index)] : 0;
        tmp[1] = 0;
        n = 2;
    } else if (type == 0x80 && req == 8) {
        tmp[0] = 1;
        n = 1;
    } else if (type == 0x81 && req == 10) {
        tmp[0] = h->alt[index % USB_MAX_IFACES];
        n = 1;
    } else if (type == 0x02 && req == 1) { /* CLEAR_FEATURE(ENDPOINT_HALT) */
        h->halted[halt_index((uint8_t)index)] = 0;
        n = 0;
    } else if (d->kind == K_KEYBOARD && (type == 0x21 || type == 0xa1)) {
        memset(tmp, 0, 8);
        n = type == 0xa1 ? (req == 1 ? 8 : 1) : 0;
    } else if (d->kind == K_STORAGE && type == 0xa1 && req == 0xfe) { /* GET_MAX_LUN */
        tmp[0] = 0;
        n = 1;
    } else if (d->kind == K_STORAGE && type == 0x21 && req == 0xff) { /* Bulk-Only reset */
        h->st = ST_CBW;
        n = 0;
    } else if (d->kind == K_TEST && (type == 0x40 || type == 0xc0)) {
        if (req == 1 && type == 0x40 && length <= sizeof(h->store)) {
            store = true;
            n = 0;
        } else if (req == 1) {
            src = h->store;
            n = h->store_len;
        } else if (req == 3 && type == 0xc0) {
            memcpy(tmp, setup, 8);
            n = 8;
        } else if (req == 4) {
            n = 0;
        } else if (req == 5) {
            h->halted[halt_index((uint8_t)value)] = 1;
            n = 0;
        }
    }
    int rc = n < 0 ? -LX_EPIPE : 0;
    if (!rc) {
        if (type & 0x80) {
            *actual = (uint32_t)n < length ? (uint32_t)n : length;
            memcpy(data, src, *actual);
        } else {
            if (store) {
                if (length) memcpy(h->store, data, length);
                h->store_len = length;
            }
            *actual = length;
        }
    }
    pthread_mutex_unlock(&h->f->lock);
    return rc;
}

static int fake_clear_halt(void *handle, int slot, uint8_t ep)
{
    struct fhandle *h = handle;
    (void)slot;
    pthread_mutex_lock(&h->f->lock);
    h->halted[halt_index(ep)] = 0;
    int rc = gone(h) ? -LX_ENODEV : 0;
    pthread_mutex_unlock(&h->f->lock);
    return rc;
}

static int fake_set_config(void *handle, uint8_t value)
{
    struct fhandle *h = handle;
    /* The test device also answers to configuration 2, a copy of the first. */
    if (value != 1 && !(value == 2 && h->d->kind == K_TEST)) return -LX_EPIPE;
    pthread_mutex_lock(&h->f->lock);
    h->config = value;
    pthread_mutex_unlock(&h->f->lock);
    return 0;
}

static int fake_set_interface(void *handle, uint8_t iface, uint8_t alt)
{
    struct fhandle *h = handle;
    pthread_mutex_lock(&h->f->lock);
    h->alt[iface % USB_MAX_IFACES] = alt;
    int rc = gone(h) ? -LX_ENODEV : 0;
    pthread_mutex_unlock(&h->f->lock);
    return rc;
}

static const struct backend_ops fake_ops = {
    .name = "fake",
    .claim_slots = 8,
    .fail_closed_bus = true, /* as on the PS5; every fake bus names its controller */
    .list = fake_list,
    .probe = fake_probe,
    .rescan = fake_rescan,
    .claim = fake_claim,
    .release = fake_release,
    .present = fake_present,
    .refresh = fake_refresh,
    .fd = fake_fd,
    .next_timeout = fake_next_timeout,
    .ep_open = fake_ep_open,
    .ep_close = fake_ep_close,
    .submit = fake_submit,
    .cancel = fake_cancel,
    .reap = fake_reap,
    .control = fake_control,
    .clear_halt = fake_clear_halt,
    .set_config = fake_set_config,
    .set_interface = fake_set_interface,
};

struct backend *fake_backend_new(const char *path)
{
    struct fake *f = calloc(1, sizeof(*f));
    if (!f) return NULL;
    f->be.ops = &fake_ops;
    pthread_mutex_init(&f->lock, NULL);
    if (path && !(f->path = strdup(path))) {
        free(f);
        return NULL;
    }
    return &f->be;
}

void fake_backend_free(struct backend *be)
{
    struct fake *f = fake_of(be);
    for (unsigned i = 0; i < FAKE_MAX; i++)
        free(f->dev[i].disk);
    pthread_mutex_destroy(&f->lock);
    free(f->path);
    free(f);
}
