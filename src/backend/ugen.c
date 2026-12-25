/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Claiming and data transfer through usb(4). The ioctls issued here are the whole set: interface driver
 * detach, configuration, alternate setting, control requests and the USB_FS family, all on the node of the
 * claimed device. Nothing the importer sends can reach another node or another ioctl.
 */
#include "ugen.h"
#include "exclude.h"
#include "usbip.h"
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#define SHORT_XFER_OK 0x0004      /* USB_SHORT_XFER_OK, ucr_flags */
#define REQUEST_TIMEOUT_MS 5000   /* the kernel's limit for USB_DO_REQUEST */
#define REATTACH_MS 3000
#define QUIET_MS 1500        /* no driver arrived for this long: the on-demand loads are done */
#define SETTLE_LIMIT_MS 8000
#define UNCONFIG_INDEX 0xff
#define CHUNK 65536u

struct ugen_slot {
    void **ptr;
    uint32_t *len;
    uint32_t cap;
    uint32_t chunk; /* bytes per kernel transfer of a one-frame transfer; 0 for isochronous */
    uint32_t done;  /* of x, by earlier pieces */
    uint8_t ep;     /* 0 when closed */
    struct ub_xfer *x;
};

struct ugen_handle {
    const struct ugen_flavor *flavor;
    int fd;
    uint32_t plugtime;
    uint8_t num_configs, config_index, host_config_index; /* current, and as the host's drivers had it */
    unsigned nifaces;
    bool claimed[USB_MAX_IFACES];
    bool had_driver;
    uint32_t ep_used; /* endpoints a transfer was opened on since the claim or configuration, by ep_bit() */
    struct usb_fs_endpoint fs[UB_MAX_SLOTS];
    struct ugen_slot slot[UB_MAX_SLOTS];
};

struct ugen_backend {
    struct backend be;
    struct backend_ops ops;
    const struct ugen_flavor *flavor;
};

static int lx_errno(int err) { return err == ENXIO || err == ENODEV ? -LX_ENODEV : -LX_EPROTO; }

/* ---- claim ----------------------------------------------------------------------------------------------- */

static int ugen_control(void *handle, const uint8_t setup[8], uint8_t *data, uint32_t *actual);

/*
 * After a control transfer an xhci controller stays at the link that ends it, in memory of the driver that made it.
 * Detaching the driver frees that memory, and the next control request starts from whatever is there by then: it is
 * never carried out and fails after REQUEST_TIMEOUT_MS. A request of our own first moves the controller to memory
 * that the kernel keeps for as long as the device. Whether the device likes the request does not matter.
 */
static void leave_driver_memory(struct ugen_handle *h)
{
    static const uint8_t get_device_descriptor[8] = { 0x80, 6, 0, 1, 0, 0, 18, 0 };
    uint8_t descriptor[18];
    uint32_t actual;
    ugen_control(h, get_device_descriptor, descriptor, &actual);
}

static int detach(struct ugen_handle *h, unsigned iface)
{
    char driver[24];
    int i = (int)iface;
    if (!ugen_iface_driver(h->fd, iface, driver, sizeof(driver), NULL, 0) && driver[0]) leave_driver_memory(h);
    return ioctl(h->fd, USB_IFACE_DRIVER_DETACH, &i) ? -errno : 0;
}

/* The claim is verified because Sony's kernel reports success when its eight slots are all taken. */
static int take(struct ugen_handle *h, unsigned iface, char *driver, size_t size)
{
    int rc = detach(h, iface);
    if (rc) return rc;
    h->claimed[iface] = true;
    rc = ugen_iface_driver(h->fd, iface, driver, size, NULL, 0);
    if (rc) return rc;
    return driver[0] ? -EBUSY : 0;
}

static void restart_toggles(struct ugen_handle *h);

/*
 * Stock FreeBSD does not keep drivers off a detached interface: usbd_set_parent_iface() ignores an interface
 * named as its own parent, which is what USB_IFACE_DRIVER_DETACH does. A driver loaded on demand, a change of
 * setting or a new configuration attaches one again, so it is detached again. Sony's copy of that function has
 * no such test (10.60, 0xc39860). Returns the number of interfaces taken back, or a negated errno.
 */
static int retake(struct ugen_handle *h)
{
    int taken = 0;
    for (unsigned i = 0; i < h->nifaces; i++) {
        char driver[24];
        if (!h->claimed[i] || ugen_iface_driver(h->fd, i, driver, sizeof(driver), NULL, 0) || !driver[0]) continue;
        logmsg("%s attached to claimed interface %u; detaching it again", driver, i);
        int rc = take(h, i, driver, sizeof(driver));
        if (rc) return rc;
        taken++;
    }
    if (taken) restart_toggles(h);
    return taken;
}

/* Detaching makes devd load drivers, which then attach: wait until they have stopped arriving. */
static int settle(struct ugen_handle *h)
{
    if (h->flavor->attach) return 0;
    uint64_t start = now_ms(), quiet = start;
    while (now_ms() - quiet < QUIET_MS) {
        int rc = retake(h);
        if (rc < 0) return rc;
        if (rc) quiet = now_ms();
        if (now_ms() - start > SETTLE_LIMIT_MS) return -EBUSY;
        nanosleep(&(struct timespec){ 0, 100000000 }, NULL);
    }
    return 0;
}

static void wait_reattach(struct ugen_handle *h)
{
    for (unsigned waited = 0; waited < REATTACH_MS; waited += 100) {
        for (unsigned i = 0; i < h->nifaces; i++) {
            char driver[24];
            int rc = ugen_iface_driver(h->fd, i, driver, sizeof(driver), NULL, 0);
            if (rc == -ENXIO) return;
            if (!rc && driver[0]) return;
        }
        nanosleep(&(struct timespec){ 0, 100000000 }, NULL);
    }
    logmsg("the host's drivers did not come back within %d ms", REATTACH_MS);
}

/* USB_SET_CONFIG only asks: the bus's explore thread changes the configuration and probes drivers later. */
static int set_config_index(struct ugen_handle *h, uint8_t index)
{
    int i = index;
    if (ioctl(h->fd, USB_SET_CONFIG, &i)) {
        int rc = -errno;
        logmsg("selecting configuration index %u: %s", index, strerror(errno));
        return rc;
    }
    for (unsigned waited = 0; waited < REATTACH_MS; waited += 20) {
        int now = -1;
        if (ioctl(h->fd, USB_GET_CONFIG, &now)) return -errno;
        if ((uint8_t)now == index) return 0;
        nanosleep(&(struct timespec){ 0, 20000000 }, NULL);
    }
    logmsg("configuration index %u did not take effect", index);
    return -ETIMEDOUT;
}

static void give_back(struct ugen_handle *h)
{
    bool any = false, changed = h->config_index != h->host_config_index;
    for (unsigned i = 0; i < USB_MAX_IFACES; i++)
        any |= h->claimed[i];
    /* The importer may have selected another configuration; the host's drivers expect their own. */
    if (changed) set_config_index(h, h->host_config_index);
    for (unsigned i = 0; i < USB_MAX_IFACES; i++) {
        if (h->claimed[i] && h->flavor->attach) {
            int rc = h->flavor->attach(h->fd, (int)i);
            if (rc) logmsg("releasing interface %u: %s", i, strerror(-rc));
        }
        h->claimed[i] = false;
    }
    if (!any) return;
    if (!h->flavor->attach && !changed && h->host_config_index != UNCONFIG_INDEX) {
        /* Setting the current configuration again is a no-op in FreeBSD: go through unconfigured. */
        set_config_index(h, UNCONFIG_INDEX);
        set_config_index(h, h->host_config_index);
    }
    if (h->had_driver) wait_reattach(h);
}

static int fs_init(struct ugen_handle *h)
{
    struct usb_fs_init init;
    memset(&init, 0, sizeof(init));
    memset(h->fs, 0, sizeof(h->fs));
    init.pEndpoints = h->fs;
    init.ep_index_max = UB_MAX_SLOTS;
    return ioctl(h->fd, USB_FS_INIT, &init) ? -errno : 0;
}

static void fs_uninit(struct ugen_handle *h)
{
    struct usb_fs_uninit uninit;
    memset(&uninit, 0, sizeof(uninit));
    ioctl(h->fd, USB_FS_UNINIT, &uninit); /* fails harmlessly when nothing is set up */
}

static void free_slot(struct ugen_slot *s)
{
    free(s->ptr);
    free(s->len);
    memset(s, 0, sizeof(*s));
}

static void destroy(struct ugen_handle *h)
{
    for (unsigned s = 0; s < UB_MAX_SLOTS; s++)
        free_slot(&h->slot[s]);
    if (h->fd >= 0) close(h->fd);
    free(h);
}

static int ugen_claim(struct backend *be, const struct usb_dev_info *info, void **handle, char *err, size_t errsz)
{
    const struct ugen_flavor *flavor = ((struct ugen_backend *)be)->flavor;
    /* Refused here as well as by the exclusion list: no caller gets the radio. */
    if (excl_is_internal_radio(info, flavor->ps5_radio)) {
        snprintf(err, errsz, "the PS5's own Bluetooth radio is never claimed");
        return -EPERM;
    }
    struct ugen_handle *h = calloc(1, sizeof(*h));
    if (!h) {
        snprintf(err, errsz, "out of memory");
        return -ENOMEM;
    }
    h->flavor = flavor;
    char path[64];
    ugen_node_path(&(struct ub_node){ info->bus, info->index }, path, sizeof(path));
    h->fd = open(path, O_RDWR | O_CLOEXEC);
    uint32_t plugtime = 0;
    int rc = 0;
    if (h->fd < 0 || ioctl(h->fd, USB_GET_PLUGTIME, &plugtime)) {
        rc = -errno;
        snprintf(err, errsz, "cannot open %s: %s", path, strerror(errno));
    } else if (plugtime != info->plugtime) {
        rc = -ENODEV;
        snprintf(err, errsz, "the device changed before it could be claimed");
    }
    int config = UNCONFIG_INDEX;
    if (!rc && info->config && ioctl(h->fd, USB_GET_CONFIG, &config)) {
        rc = -errno;
        snprintf(err, errsz, "USB_GET_CONFIG: %s", strerror(errno));
    }
    h->plugtime = plugtime;
    h->config_index = h->host_config_index = (uint8_t)config;
    h->num_configs = info->num_configs;
    h->nifaces = info->nifaces;
    for (unsigned i = 0; i < info->nifaces; i++)
        if (info->iface[i].driver[0]) h->had_driver = true;

    for (unsigned i = 0; !rc && i < h->nifaces; i++) {
        if (flavor->attach && !i) {
            /* Releasing an interface nobody claimed only re-probes. Claim nothing on a system without it. */
            rc = flavor->attach(h->fd, (int)i);
            if (rc) {
                snprintf(err, errsz, "this system cannot release a claim (%s)", strerror(-rc));
                break;
            }
        }
        char driver[24] = "";
        rc = take(h, i, driver, sizeof(driver));
        if (rc == -EBUSY)
            snprintf(err, errsz, "%s stayed on interface %u (no free claim slot or the driver refused)", driver, i);
        else if (rc)
            snprintf(err, errsz, "detaching interface %u: %s", i, strerror(-rc));
    }
    /* The importer expects default settings; a host driver may have selected another. */
    for (unsigned i = 0; !rc && i < h->nifaces; i++) {
        struct usb_alt_interface alt = { (uint8_t)i, 0 };
        if (ioctl(h->fd, USB_GET_ALTINTERFACE, &alt) || !alt.uai_alt_index) continue;
        alt.uai_alt_index = 0;
        if (ioctl(h->fd, USB_SET_ALTINTERFACE, &alt)) {
            rc = -errno;
            snprintf(err, errsz, "resetting interface %u: %s", i, strerror(errno));
        }
    }
    if (!rc && (rc = settle(h))) snprintf(err, errsz, "a host driver keeps attaching: %s", strerror(-rc));
    if (!rc && (rc = fs_init(h))) snprintf(err, errsz, "USB_FS_INIT: %s", strerror(-rc));
    if (rc) {
        if (h->fd >= 0) give_back(h);
        destroy(h);
        return rc;
    }
    *handle = h;
    return 0;
}

static void ugen_release(struct backend *be, void *handle)
{
    (void)be;
    struct ugen_handle *h = handle;
    fs_uninit(h);
    uint32_t plugtime;
    if (!ioctl(h->fd, USB_GET_PLUGTIME, &plugtime) && plugtime == h->plugtime) give_back(h);
    destroy(h);
}

static int ugen_present(void *handle)
{
    struct ugen_handle *h = handle;
    uint32_t plugtime;
    if (ioctl(h->fd, USB_GET_PLUGTIME, &plugtime) || plugtime != h->plugtime) return -ENODEV;
    if (!h->flavor->attach) return retake(h) < 0 ? -EBUSY : 0;
    /* Under Sony's claim table no driver can attach; one that has means the claim is gone. */
    for (unsigned i = 0; i < h->nifaces; i++) {
        char driver[24];
        if (h->claimed[i] && !ugen_iface_driver(h->fd, i, driver, sizeof(driver), NULL, 0) && driver[0]) {
            logmsg("%s attached to claimed interface %u", driver, i);
            return -EBUSY;
        }
    }
    return 0;
}

static int ugen_refresh(void *handle, struct usb_dev_info *info)
{
    struct ugen_handle *h = handle;
    memset(info, 0, sizeof(*info));
    int rc = ugen_probe_fd(h->fd, info, NULL);
    if (rc) usb_info_free(info);
    return rc ? lx_errno(-rc) : 0;
}

static int ugen_fd(void *handle) { return ((struct ugen_handle *)handle)->fd; }
static int ugen_next_timeout(void *handle)
{
    (void)handle;
    return -1;
}

/* ---- transfers ------------------------------------------------------------------------------------------- */

static unsigned ep_bit(uint8_t ep) { return (ep & 15u) | (ep & 0x80 ? 16 : 0); }

static void clear_halt_now(struct ugen_handle *h, uint8_t ep)
{
    const uint8_t setup[8] = { 0x02, 1, 0, 0, ep, 0, 0, 0 };
    uint32_t actual;
    int rc = ugen_control(h, setup, NULL, &actual);
    if (rc) logmsg("restarting the data toggle of endpoint %02x: error %d", ep, -rc);
}

/* A host driver may have used the endpoints in between. */
static void restart_toggles(struct ugen_handle *h)
{
    for (unsigned i = 0; i < 32; i++)
        if (h->ep_used & (1u << i)) clear_halt_now(h, (uint8_t)((i & 15) | (i & 16 ? 0x80 : 0)));
}

/*
 * Opening a transfer on an endpoint that has no other one restarts the host's data toggle (xhci: sequence number)
 * but not the device's, and the next transfer is lost (seen on FreeBSD's xhci). Clearing the halt restarts both.
 * The first use of an endpoint since the claim or a new configuration needs nothing.
 */
static bool needs_resync(struct ugen_handle *h, uint8_t ep)
{
    bool used = h->ep_used & (1u << ep_bit(ep));
    h->ep_used |= 1u << ep_bit(ep);
    if (!used) return false;
    for (unsigned i = 0; i < UB_MAX_SLOTS; i++)
        if (h->slot[i].ep == ep) return false;
    return true;
}

static int ugen_ep_open(void *handle, unsigned slot, uint8_t ep, uint32_t bufsize, uint32_t frames)
{
    struct ugen_handle *h = handle;
    struct ugen_slot *s = &h->slot[slot];
    free_slot(s);
    s->ptr = calloc(frames, sizeof(*s->ptr));
    s->len = calloc(frames, sizeof(*s->len));
    if (!s->ptr || !s->len) {
        free_slot(s);
        return -LX_ENOMEM;
    }
    /* A kernel transfer over 64 KiB fails on xhci (seen on FreeBSD 11.4 and 14.4), so longer ones go in pieces. */
    uint32_t wanted = frames == 1 && bufsize > CHUNK ? CHUNK : bufsize;
    struct usb_fs_open open_;
    memset(&open_, 0, sizeof(open_));
    open_.max_bufsize = wanted;
    open_.max_frames = frames;
    open_.ep_index = (uint8_t)slot;
    open_.ep_no = ep;
    if (ioctl(h->fd, USB_FS_OPEN, &open_)) {
        int rc = errno == ENXIO ? -LX_ENODEV : -LX_ENOMEM;
        logmsg("USB_FS_OPEN ep %02x, %u bytes, %u frames: %s", ep, bufsize, frames, strerror(errno));
        free_slot(s);
        return rc;
    }
    s->cap = frames;
    if (open_.max_bufsize < wanted || open_.max_frames < frames) {
        logmsg("USB_FS_OPEN ep %02x gave %u bytes and %u frames of %u and %u", ep, open_.max_bufsize,
               open_.max_frames, wanted, frames);
        struct usb_fs_close close_ = { (uint8_t)slot };
        ioctl(h->fd, USB_FS_CLOSE, &close_);
        free_slot(s);
        return -LX_ENOMEM;
    }
    if (frames == 1) s->chunk = wanted;
    int rc = needs_resync(h, ep);
    s->ep = ep;
    return rc;
}

static void ugen_ep_close(void *handle, unsigned slot)
{
    struct ugen_handle *h = handle;
    struct usb_fs_close close_ = { (uint8_t)slot };
    ioctl(h->fd, USB_FS_CLOSE, &close_); /* already gone after a reconfiguration */
    free_slot(&h->slot[slot]);
}

/* Hand the kernel x, or the next piece of it. */
static int start_piece(struct ugen_handle *h, unsigned slot)
{
    struct ugen_slot *s = &h->slot[slot];
    const struct ub_xfer *x = s->x;
    bool last = true;
    if (s->chunk) {
        uint32_t left = x->frame_len[0] - s->done;
        last = left <= s->chunk;
        s->ptr[0] = x->buf ? x->buf + x->frame_off[0] + s->done : NULL;
        s->len[0] = last ? left : s->chunk;
    } else {
        for (uint32_t i = 0; i < x->nframes; i++) {
            s->ptr[i] = x->buf ? x->buf + x->frame_off[i] : NULL;
            s->len[i] = x->frame_len[i];
        }
    }
    struct usb_fs_endpoint *fs = &h->fs[slot];
    memset(fs, 0, sizeof(*fs));
    fs->ppBuffer = s->ptr;
    fs->pLength = s->len;
    fs->nFrames = x->nframes;
    fs->timeout = USB_FS_TIMEOUT_NONE; /* the importer unlinks what it stops waiting for */
    if (x->flags & UB_SHORT_OK) fs->flags |= USB_FS_FLAG_SINGLE_SHORT_OK | USB_FS_FLAG_MULTI_SHORT_OK;
    if ((x->flags & UB_ZLP) && last) fs->flags |= USB_FS_FLAG_FORCE_SHORT;
    if (x->nframes > 1) fs->flags |= USB_FS_FLAG_MULTI_SHORT_OK; /* isochronous packets vary */
    struct usb_fs_start start = { (uint8_t)slot };
    return ioctl(h->fd, USB_FS_START, &start) ? lx_errno(errno) : 0;
}

static int ugen_submit(void *handle, unsigned slot, struct ub_xfer *x)
{
    struct ugen_handle *h = handle;
    struct ugen_slot *s = &h->slot[slot];
    if (x->nframes > s->cap) return -LX_EINVAL;
    s->x = x;
    s->done = 0;
    int rc = start_piece(h, slot);
    if (rc) s->x = NULL;
    return rc;
}

static void ugen_cancel(void *handle, unsigned slot)
{
    struct ugen_handle *h = handle;
    struct usb_fs_stop stop = { (uint8_t)slot };
    ioctl(h->fd, USB_FS_STOP, &stop);
}

/* USB_ERR_* from <dev/usb/usbdi.h> */
static int usb_error(int status)
{
    switch (status) {
    case 0: return 0;
    case 3: return -LX_EINVAL;      /* INVAL */
    case 4: return -LX_ENOMEM;      /* NOMEM */
    case 5: return -LX_ECONNRESET;  /* CANCELLED */
    case 20: return -LX_ETIMEDOUT;  /* TIMEOUT */
    case 22: return -LX_EPIPE;      /* STALLED */
    default: return -LX_EPROTO;
    }
}

static int ugen_reap(void *handle, unsigned *slot)
{
    struct ugen_handle *h = handle;
    for (;;) {
        struct usb_fs_complete done = { 0 };
        if (ioctl(h->fd, USB_FS_COMPLETE, &done)) return errno == EBUSY ? 0 : -ENODEV;
        if (done.ep_index >= UB_MAX_SLOTS) return -ENODEV;
        struct ugen_slot *s = &h->slot[done.ep_index];
        struct ub_xfer *x = s->x;
        if (!x) continue; /* left over from a closed slot */
        const struct usb_fs_endpoint *fs = &h->fs[done.ep_index];
        x->status = usb_error(fs->status);
        if (s->chunk) {
            uint32_t asked = x->frame_len[0] - s->done;
            if (asked > s->chunk) asked = s->chunk;
            uint32_t got = !x->status && fs->aFrames ? s->len[0] : 0;
            s->done += got;
            /* A full piece with more to move: go on. Anything else ends the transfer. */
            if (!x->status && got == asked && s->done < x->frame_len[0]) {
                x->status = start_piece(h, done.ep_index);
                if (!x->status) continue;
            }
            x->frame_len[0] = x->actual = s->done;
        } else {
            x->actual = 0;
            for (uint32_t i = 0; i < x->nframes; i++) {
                uint32_t got = !x->status && i < fs->aFrames ? s->len[i] : 0;
                x->frame_len[i] = got;
                x->actual += got;
            }
        }
        s->x = NULL;
        *slot = done.ep_index;
        return 1;
    }
}

/* ---- control --------------------------------------------------------------------------------------------- */

static int ugen_control(void *handle, const uint8_t setup[8], uint8_t *data, uint32_t *actual)
{
    struct ugen_handle *h = handle;
    struct usb_ctl_request r;
    memset(&r, 0, sizeof(r));
    _Static_assert(sizeof(r.ucr_request) == 8, "setup packet");
    memcpy(&r.ucr_request, setup, 8);
    r.ucr_data = data;
    r.ucr_flags = setup[0] & 0x80 ? SHORT_XFER_OK : 0;
    uint64_t start = now_ms();
    if (ioctl(h->fd, USB_DO_REQUEST, &r)) {
        uint32_t plugtime;
        if (errno == ENXIO || ioctl(h->fd, USB_GET_PLUGTIME, &plugtime)) return -LX_ENODEV;
        /* The kernel reports every failed request as EIO; a stall is by far the usual one. */
        return now_ms() - start >= REQUEST_TIMEOUT_MS - 100 ? -LX_ETIMEDOUT : -LX_EPIPE;
    }
    *actual = r.ucr_actlen;
    return 0;
}

static int ugen_clear_halt(void *handle, int slot, uint8_t ep)
{
    struct ugen_handle *h = handle;
    if (slot >= 0) {
        struct usb_fs_clear_stall_sync clear = { (uint8_t)slot };
        if (!ioctl(h->fd, USB_FS_CLEAR_STALL_SYNC, &clear)) return 0;
    }
    /* The kernel resets the data toggle for this request too. */
    const uint8_t setup[8] = { 0x02, 1, 0, 0, ep, 0, 0, 0 };
    uint32_t actual;
    return ugen_control(h, setup, NULL, &actual);
}

static int config_index_of(struct ugen_handle *h, uint8_t value)
{
    for (unsigned i = 0; i < h->num_configs; i++) {
        uint8_t head[9];
        struct usb_gen_descriptor d;
        memset(&d, 0, sizeof(d));
        d.ugd_data = head;
        d.ugd_maxlen = sizeof(head);
        d.ugd_config_index = (uint8_t)i;
        if (!ioctl(h->fd, USB_GET_FULL_DESC, &d) && d.ugd_actlen >= sizeof(head) && head[5] == value) return (int)i;
    }
    return -1;
}

static int ugen_set_config(void *handle, uint8_t value)
{
    struct ugen_handle *h = handle;
    int index = config_index_of(h, value);
    if (index < 0) return -LX_EPIPE;
    fs_uninit(h);
    /* Sony's claim records outlive the configuration and would stop the new interfaces being detached. */
    if (h->flavor->attach)
        for (unsigned i = 0; i < USB_MAX_IFACES; i++)
            if (h->claimed[i]) h->flavor->attach(h->fd, (int)i);
    memset(h->claimed, 0, sizeof(h->claimed));
    h->ep_used = 0;
    int set = set_config_index(h, (uint8_t)index);
    if (set) return set == -ENXIO ? -LX_ENODEV : -EBUSY;
    h->config_index = (uint8_t)index;
    struct usb_dev_info *info = calloc(1, sizeof(*info));
    if (!info) return -EBUSY;
    int rc = ugen_probe_fd(h->fd, info, NULL);
    h->nifaces = rc ? 0 : info->nifaces;
    usb_info_free(info);
    free(info);
    for (unsigned i = 0; !rc && i < h->nifaces; i++) {
        char driver[24];
        rc = take(h, i, driver, sizeof(driver));
    }
    if (!rc) rc = settle(h);
    if (!rc) rc = fs_init(h);
    return rc ? -EBUSY : 0;
}

static int ugen_set_interface(void *handle, uint8_t iface, uint8_t alt)
{
    struct ugen_handle *h = handle;
    struct usb_alt_interface ai = { iface, alt };
    fs_uninit(h);
    int rc = 0;
    if (ioctl(h->fd, USB_SET_ALTINTERFACE, &ai)) rc = errno == ENXIO ? -LX_ENODEV : -LX_EPIPE;
    /* The kernel probes drivers again after a change of setting. */
    char driver[24] = "";
    if (rc != -LX_ENODEV && !ugen_iface_driver(h->fd, iface, driver, sizeof(driver), NULL, 0) && driver[0]) {
        if (h->flavor->attach) h->flavor->attach(h->fd, iface);
        if (take(h, iface, driver, sizeof(driver))) return -EBUSY;
    }
    if (rc != -LX_ENODEV && fs_init(h)) return -EBUSY;
    return rc;
}

static int ugen_list_nodes(struct backend *be, struct ub_node *out, unsigned max)
{
    (void)be;
    return ugen_list(out, max);
}

static int ugen_probe_node(struct backend *be, const struct ub_node *node, struct usb_dev_info *info)
{
    (void)be;
    return ugen_probe(node, info, NULL);
}

static void load_quirks(struct backend *be)
{
    (void)be;
    int rc = ugen_quirks_load();
    if (rc < 0) logmsg("quirk table unreadable: %s", strerror(-rc));
}

struct backend *ugen_backend_new(const struct ugen_flavor *flavor)
{
    struct ugen_backend *u = calloc(1, sizeof(*u));
    if (!u) return NULL;
    u->flavor = flavor;
    u->ops = (struct backend_ops){
        .name = flavor->name,
        .claim_slots = 8, /* Sony's table; stock FreeBSD is held to the same */
        .ps5_radio = flavor->ps5_radio,
        .list = ugen_list_nodes,
        .probe = ugen_probe_node,
        .rescan = load_quirks,
        .claim = ugen_claim,
        .release = ugen_release,
        .present = ugen_present,
        .refresh = ugen_refresh,
        .fd = ugen_fd,
        .next_timeout = ugen_next_timeout,
        .ep_open = ugen_ep_open,
        .ep_close = ugen_ep_close,
        .submit = ugen_submit,
        .cancel = ugen_cancel,
        .reap = ugen_reap,
        .control = ugen_control,
        .clear_halt = ugen_clear_halt,
        .set_config = ugen_set_config,
        .set_interface = ugen_set_interface,
    };
    u->be.ops = &u->ops;
    load_quirks(&u->be);
    return &u->be;
}
