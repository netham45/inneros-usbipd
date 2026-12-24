/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "urb.h"
#include "util.h"

#include <errno.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#define EPQ_COUNT 32            /* 16 endpoint numbers, two directions */
#define SLOT_BYTES_MAX (8u << 20) /* host transfer buffers held by open slots */
#define BUF_MIN_SHIFT 12
#define BULK_SLOT_BYTES 65536u
#define BUF_CLASSES 9           /* 4 KiB .. 1 MiB */
#define SLOT_WAIT (-100000)     /* no slot now; not an errno */

enum urb_state { U_FREE, U_FILLING, U_QUEUED, U_ACTIVE, U_CONTROL, U_REPLY };
enum job_kind { JOB_CONTROL, JOB_CLEAR_HALT, JOB_SET_CONFIG, JOB_SET_INTERFACE };

struct urb {
    struct msg msg;
    struct engine *e;
    struct urb *qnext;
    enum urb_state state;
    bool unlinked; /* the guest asked for it; unlink_seq answers */
    bool requeue;  /* cancelled by us to be run again */
    bool dead;     /* nobody wants a reply */
    uint32_t seqnum, unlink_seq, flags, order;
    uint8_t ep; /* address, bit 7 = IN; 0 for control */
    uint8_t setup[8];

    uint8_t *buf;
    int cls; /* buffer class, -1 without a buffer */
    uint32_t len;

    uint32_t npackets; /* isochronous; 0 otherwise */
    uint32_t iso_cap;
    uint8_t *iso;      /* wire descriptors, rewritten for the reply */
    uint32_t *flen, *foff;
    uint32_t one_len, one_off;
    struct ub_xfer x;
};

struct epq {
    struct urb *head, *tail;
    uint8_t nslots;  /* open slots */
    uint8_t nactive;
    bool halting;    /* a clear-halt is in progress */
};

struct slot {
    bool open, reserved;
    uint8_t epi;
    uint32_t bufsize, frames;
    struct urb *urb;
};

struct job {
    enum job_kind kind;
    bool running;
    uint8_t ep, value, iface, alt;
    int slot;
    uint8_t setup[8];
    uint8_t *data;
    uint32_t actual;
    int result;
    struct usb_dev_info info; /* refreshed after set_config */
};

struct engine {
    struct backend *be;
    void *h;
    const struct engine_ops *ops;
    void *ctx;
    struct usb_config *cfg;
    uint8_t alt[USB_MAX_IFACES];
    bool dead, quiescing;
    uint32_t order;

    struct urb *rec[URB_MAX_RECORDS];
    unsigned nrec;
    struct urb *free_rec; /* chained on qnext */
    struct urb *ctrl_head, *ctrl_tail, *ctrl_active;
    struct job job;

    struct epq ep[EPQ_COUNT];
    unsigned next_epi; /* round-robin start */
    struct slot slot[UB_MAX_SLOTS];
    unsigned nactive;
    uint32_t slot_bytes;

    void *cache[BUF_CLASSES]; /* free buffers, chained through their first word */
    uint32_t buf_used, buf_cached;
};

static void pump(struct engine *e);

static unsigned epi_of(uint8_t addr) { return (addr & 0x0f) | (addr & 0x80 ? 16 : 0); }

/* ---- buffers -------------------------------------------------------------------------------------------- */

static void cache_drop(struct engine *e)
{
    for (int c = 0; c < BUF_CLASSES; c++) {
        while (e->cache[c]) {
            void *p = e->cache[c];
            e->cache[c] = *(void **)p;
            free(p);
        }
    }
    e->buf_cached = 0;
}

static uint8_t *buf_get(struct engine *e, uint32_t len, int *cls)
{
    int c = 0;
    while ((1u << (BUF_MIN_SHIFT + c)) < len)
        c++;
    uint32_t size = 1u << (BUF_MIN_SHIFT + c);
    if (e->buf_used + size > URB_MAX_PENDING) return NULL;
    void *p = e->cache[c];
    if (p) {
        e->cache[c] = *(void **)p;
        e->buf_cached -= size;
    } else {
        if (e->buf_used + e->buf_cached + size > URB_MAX_PENDING) cache_drop(e);
        if (!(p = malloc(size))) return NULL;
    }
    e->buf_used += size;
    *cls = c;
    return p;
}

static void buf_put(struct engine *e, uint8_t *p, int cls)
{
    uint32_t size = 1u << (BUF_MIN_SHIFT + cls);
    *(void **)p = e->cache[cls];
    e->cache[cls] = p;
    e->buf_used -= size;
    e->buf_cached += size;
}

/* ---- records -------------------------------------------------------------------------------------------- */

struct urb *engine_get(struct engine *e, uint32_t len, uint32_t npackets)
{
    struct urb *u = e->free_rec;
    if (u) {
        e->free_rec = u->qnext;
    } else {
        if (e->nrec == URB_MAX_RECORDS || !(u = calloc(1, sizeof(*u)))) return NULL;
        u->e = e;
        e->rec[e->nrec++] = u;
    }
    u->qnext = NULL;
    u->unlinked = u->requeue = u->dead = false;
    u->buf = NULL;
    u->cls = -1;
    u->len = len;
    u->npackets = npackets;
    u->ep = 0;
    u->flags = 0;
    u->state = U_FILLING;
    if (npackets > u->iso_cap) {
        uint8_t *iso = realloc(u->iso, (size_t)npackets * USBIP_ISO_LEN);
        if (iso) u->iso = iso;
        uint32_t *flen = realloc(u->flen, npackets * sizeof(*flen));
        if (flen) u->flen = flen;
        uint32_t *foff = realloc(u->foff, npackets * sizeof(*foff));
        if (foff) u->foff = foff;
        if (!iso || !flen || !foff) goto fail;
        u->iso_cap = npackets;
    }
    if (len && !(u->buf = buf_get(e, len, &u->cls))) goto fail;
    return u;
fail:
    engine_put(e, u);
    return NULL;
}

uint8_t *urb_data(struct urb *u) { return u->buf; }
uint8_t *urb_iso(struct urb *u) { return u->iso; }

void engine_put(struct engine *e, struct urb *u)
{
    if (u->buf) buf_put(e, u->buf, u->cls);
    u->buf = NULL;
    u->state = U_FREE;
    u->qnext = e->free_rec;
    e->free_rec = u;
}

/* ---- replies -------------------------------------------------------------------------------------------- */

static void free_msg(struct msg *m) { free(m); }

static struct msg *new_msg(size_t tail)
{
    struct msg *m = calloc(1, sizeof(*m) + tail);
    if (!m) return NULL;
    m->hdr_len = USBIP_HDR_LEN;
    m->sent = free_msg;
    return m;
}

static void reply_unlink(struct engine *e, uint32_t seqnum, int status)
{
    struct msg *m = new_msg(0);
    if (!m) return;
    usbip_put_ret_unlink(m->hdr, seqnum, status);
    e->ops->reply(e->ctx, m);
}

void engine_refuse(struct engine *e, uint32_t seqnum, int status, const uint8_t *iso, uint32_t npackets)
{
    struct msg *m = new_msg((size_t)npackets * USBIP_ISO_LEN);
    if (!m) return;
    uint8_t *tail = (uint8_t *)(m + 1);
    for (uint32_t i = 0; i < npackets; i++) {
        struct usbip_iso d;
        usbip_get_iso(iso + i * USBIP_ISO_LEN, &d);
        d.actual_length = 0;
        d.status = status;
        usbip_put_iso(tail + i * USBIP_ISO_LEN, &d);
    }
    m->tail = tail;
    m->tail_len = npackets * USBIP_ISO_LEN;
    usbip_put_ret_submit(m->hdr, seqnum, status, 0, npackets, npackets);
    e->ops->reply(e->ctx, m);
}

static void urb_sent(struct msg *m)
{
    struct urb *u = (struct urb *)((char *)m - offsetof(struct urb, msg));
    engine_put(u->e, u);
}

/* Queue the RET_SUBMIT of u, which owns its buffer until the reply is written. */
static void reply_submit(struct engine *e, struct urb *u, int status, uint32_t actual)
{
    bool in = u->ep ? (u->ep & 0x80) != 0 : (u->setup[0] & 0x80) != 0;
    /* A Linux server answers a non-isochronous URB with a packet count of 0, not the 0xffffffff the protocol
     * description gives; vhci copies the field into the URB, so follow the server it is used with. */
    uint32_t errors = 0, data = in ? actual : 0, np = 0;
    if (u->npackets) {
        uint32_t packed = 0;
        for (uint32_t i = 0; i < u->npackets; i++) {
            struct usbip_iso d;
            usbip_get_iso(u->iso + i * USBIP_ISO_LEN, &d);
            uint32_t got = status || u->x.status ? 0 : u->flen[i];
            d.actual_length = got;
            d.status = status;
            if (status) errors++;
            usbip_put_iso(u->iso + i * USBIP_ISO_LEN, &d);
            /* IN packets travel back to back; the importer spreads them out again. */
            if (in && got) {
                if (packed != u->foff[i]) memmove(u->buf + packed, u->buf + u->foff[i], got);
                packed += got;
            }
        }
        data = in ? packed : 0;
        np = u->npackets;
    }
    struct msg *m = &u->msg;
    usbip_put_ret_submit(m->hdr, u->seqnum, status, actual, np, errors);
    m->hdr_len = USBIP_HDR_LEN;
    m->data = u->buf;
    m->data_len = data;
    m->tail = u->iso;
    m->tail_len = u->npackets * USBIP_ISO_LEN;
    m->sent = urb_sent;
    u->state = U_REPLY;
    e->ops->reply(e->ctx, m);
}

/* The transfer of u is over. cancelled: it ended because it was stopped. */
static void complete(struct engine *e, struct urb *u, int status, uint32_t actual, bool cancelled)
{
    if (u->dead) {
        engine_put(e, u);
        return;
    }
    if (u->unlinked && cancelled) {
        reply_unlink(e, u->unlink_seq, -LX_ECONNRESET);
        engine_put(e, u);
        return;
    }
    bool unlinked = u->unlinked;
    uint32_t unlink_seq = u->unlink_seq;
    reply_submit(e, u, status, actual);
    if (unlinked) reply_unlink(e, unlink_seq, 0);
}

/* ---- queues --------------------------------------------------------------------------------------------- */

static void q_push(struct urb **head, struct urb **tail, struct urb *u)
{
    u->qnext = NULL;
    if (*tail)
        (*tail)->qnext = u;
    else
        *head = u;
    *tail = u;
}

static struct urb *q_pop(struct urb **head, struct urb **tail)
{
    struct urb *u = *head;
    if (u) {
        *head = u->qnext;
        if (!*head) *tail = NULL;
        u->qnext = NULL;
    }
    return u;
}

static void q_remove(struct urb **head, struct urb **tail, struct urb *u)
{
    struct urb *prev = NULL;
    for (struct urb *i = *head; i; prev = i, i = i->qnext) {
        if (i != u) continue;
        if (prev)
            prev->qnext = u->qnext;
        else
            *head = u->qnext;
        if (*tail == u) *tail = prev;
        u->qnext = NULL;
        return;
    }
}

/* Put a stopped URB back in arrival order. */
static void q_requeue(struct epq *q, struct urb *u)
{
    struct urb **link = &q->head;
    while (*link && (int32_t)((*link)->order - u->order) < 0)
        link = &(*link)->qnext;
    u->qnext = *link;
    *link = u;
    if (!u->qnext) q->tail = u;
    u->state = U_QUEUED;
}

/* ---- slots ---------------------------------------------------------------------------------------------- */

static void slot_close(struct engine *e, unsigned s)
{
    struct slot *sl = &e->slot[s];
    if (!sl->open) return;
    e->be->ops->ep_close(e->h, s);
    e->slot_bytes -= sl->bufsize;
    e->ep[sl->epi].nslots--;
    sl->open = sl->reserved = false;
}

static uint32_t pow2_at_least(uint32_t v, uint32_t min)
{
    uint32_t r = min;
    while (r < v)
        r <<= 1;
    return r;
}

static void dispatch_job(struct engine *e);

/* An idle slot able to carry u on its endpoint, SLOT_WAIT, or a negated Linux errno. */
static int find_slot(struct engine *e, unsigned epi, const struct usb_ep_desc *d, const struct urb *u)
{
    /* A bulk slot takes a transfer of any length (backend.h), so it is never opened again to grow. */
    uint32_t bytes = (d->attr & 3) == 2 ? BULK_SLOT_BYTES : pow2_at_least(u->len, 1u << BUF_MIN_SHIFT);
    uint32_t frames = u->npackets ? pow2_at_least(u->npackets, 8) : 1;
    struct epq *q = &e->ep[epi];
    int small = -1;
    for (unsigned s = 0; s < UB_MAX_SLOTS; s++) {
        struct slot *sl = &e->slot[s];
        if (!sl->open || sl->epi != epi || sl->urb || sl->reserved) continue;
        if (sl->bufsize >= bytes && sl->frames >= frames) return (int)s;
        small = (int)s;
    }
    /* Opening and closing may wait for a control transfer in progress; do it when there is none. */
    if (e->job.running) return SLOT_WAIT;
    unsigned type = d->attr & 3, per_ep = type == 3 ? 2 : 4;
    int free_s = -1;
    if (small >= 0) {
        slot_close(e, (unsigned)small);
        free_s = small;
    } else if (q->nslots < per_ep) {
        for (unsigned s = 0; s < UB_MAX_SLOTS && free_s < 0; s++)
            if (!e->slot[s].open) free_s = (int)s;
    }
    /* Make room by closing idle slots of other endpoints, but only for an endpoint that would have none. */
    if (!q->nslots) {
        for (unsigned s = 0; s < UB_MAX_SLOTS && (free_s < 0 || e->slot_bytes + bytes > SLOT_BYTES_MAX); s++) {
            struct slot *sl = &e->slot[s];
            if (!sl->open || sl->urb || sl->reserved) continue;
            slot_close(e, s);
            if (free_s < 0) free_s = (int)s;
        }
    }
    if (free_s < 0 || (e->slot_bytes + bytes > SLOT_BYTES_MAX && (q->nslots || e->nactive))) return SLOT_WAIT;
    int rc = e->be->ops->ep_open(e->h, (unsigned)free_s, u->ep, bytes, frames);
    if (rc < 0) return q->nslots ? SLOT_WAIT : rc;
    struct slot *sl = &e->slot[free_s];
    *sl = (struct slot){ true, false, (uint8_t)epi, bytes, frames, NULL };
    q->nslots++;
    e->slot_bytes += bytes;
    if (!rc) return free_s;
    /* The clear-halt is a control request, which a device that does not answer holds for seconds: it runs on a
     * worker like any other, and the endpoint's transfers wait for it. */
    e->job.kind = JOB_CLEAR_HALT;
    e->job.ep = u->ep;
    e->job.slot = -1;
    q->halting = true;
    dispatch_job(e);
    return SLOT_WAIT;
}

/* ---- transfers ------------------------------------------------------------------------------------------ */

/* Whether a transfer the backend moves in pieces is in flight: its later pieces are not queued yet, so nothing
 * may be queued behind it. */
static bool in_pieces(const struct engine *e, unsigned epi)
{
    for (unsigned s = 0; s < UB_MAX_SLOTS; s++) {
        const struct slot *sl = &e->slot[s];
        if (sl->urb && sl->epi == epi && !sl->urb->npackets && sl->urb->len > BULK_SLOT_BYTES) return true;
    }
    return false;
}

static void start_endpoint(struct engine *e, unsigned epi)
{
    struct epq *q = &e->ep[epi];
    while (q->head && !q->halting && !e->dead && !e->quiescing && !in_pieces(e, epi)) {
        struct urb *u = q->head;
        const struct usb_ep_desc *d = usb_config_ep(e->cfg, e->alt, u->ep);
        int s = d ? find_slot(e, epi, d, u) : -LX_ENOENT;
        if (s == SLOT_WAIT) return;
        q_pop(&q->head, &q->tail);
        if (s < 0) {
            complete(e, u, s, 0, false);
            continue;
        }
        struct ub_xfer *x = &u->x;
        x->buf = u->buf;
        x->length = u->len;
        if (u->npackets) {
            x->nframes = u->npackets;
            x->frame_len = u->flen;
            x->frame_off = u->foff;
        } else {
            u->one_len = u->len;
            u->one_off = 0;
            x->nframes = 1;
            x->frame_len = &u->one_len;
            x->frame_off = &u->one_off;
        }
        x->flags = 0;
        if (u->ep & 0x80)
            x->flags |= UB_SHORT_OK;
        else if ((u->flags & USBIP_URB_ZERO_PACKET) && u->len && (d->mps & 0x7ff) && !(u->len % (d->mps & 0x7ff)))
            x->flags |= UB_ZLP;
        x->status = 0;
        x->actual = 0;
        int rc = e->be->ops->submit(e->h, (unsigned)s, x);
        if (rc) {
            complete(e, u, rc, 0, false);
            continue;
        }
        u->state = U_ACTIVE;
        e->slot[s].urb = u;
        q->nactive++;
        e->nactive++;
    }
}

static void stop_slot(struct engine *e, const struct urb *u)
{
    for (unsigned s = 0; s < UB_MAX_SLOTS; s++) {
        if (e->slot[s].urb != u) continue;
        e->be->ops->cancel(e->h, s);
        return;
    }
}

/* ---- control transfers ---------------------------------------------------------------------------------- */

static void dispatch_job(struct engine *e)
{
    if (e->quiescing) {
        for (unsigned s = 0; s < UB_MAX_SLOTS; s++)
            slot_close(e, s);
    }
    e->job.running = true;
    e->job.actual = 0;
    e->job.result = 0;
    e->ops->job(e->ctx, e);
}

/* Configuration and alternate setting changes need every transfer stopped first. */
static void quiesce(struct engine *e)
{
    e->quiescing = true;
    for (unsigned s = 0; s < UB_MAX_SLOTS; s++) {
        struct urb *u = e->slot[s].urb;
        if (!u) continue;
        if (!u->unlinked && !u->dead) u->requeue = true;
        e->be->ops->cancel(e->h, s);
    }
}

/* Start the control transfer at the head of the queue; false when it finished without a job. */
static void start_control(struct engine *e)
{
    while (!e->ctrl_active && !e->job.running && e->ctrl_head && !e->dead) {
        struct urb *u = q_pop(&e->ctrl_head, &e->ctrl_tail);
        const uint8_t *st = u->setup;
        uint16_t value = (uint16_t)(st[2] | (st[3] << 8)), index = (uint16_t)(st[4] | (st[5] << 8));
        struct job *j = &e->job;
        j->kind = JOB_CONTROL;
        memcpy(j->setup, st, 8);
        j->data = u->buf;
        if (st[0] == 0x00 && st[1] == 5) { /* SET_ADDRESS belongs to the host */
            complete(e, u, -LX_EPIPE, 0, false);
            continue;
        }
        if (st[0] == 0x00 && st[1] == 9) { /* SET_CONFIGURATION */
            uint8_t v = (uint8_t)value;
            /* Reapplying the current configuration would let the host's drivers attach again. The toggles it
             * would reset are the host controller's and the device's, which stay consistent without it. */
            if (!v || v == e->cfg->value) {
                complete(e, u, 0, 0, false);
                continue;
            }
            j->kind = JOB_SET_CONFIG;
            j->value = v;
        } else if (st[0] == 0x01 && st[1] == 11) { /* SET_INTERFACE */
            int idx = usb_config_iface_index(e->cfg, (uint8_t)index);
            if (idx < 0 || !usb_config_alt(e->cfg, (unsigned)idx, (uint8_t)value)) {
                complete(e, u, -LX_EPIPE, 0, false);
                continue;
            }
            if (e->alt[idx] == (uint8_t)value) {
                complete(e, u, 0, 0, false);
                continue;
            }
            j->kind = JOB_SET_INTERFACE;
            j->iface = (uint8_t)idx;
            j->alt = (uint8_t)value;
        } else if (st[0] == 0x02 && st[1] == 1 && !value && (index & 0x0f) &&
                   usb_config_ep(e->cfg, e->alt, (uint8_t)(index & 0x8f))) { /* CLEAR_FEATURE(ENDPOINT_HALT) */
            unsigned epi = epi_of((uint8_t)(index & 0x8f));
            j->kind = JOB_CLEAR_HALT;
            j->ep = (uint8_t)(index & 0x8f);
            j->slot = -1;
            for (unsigned s = 0; s < UB_MAX_SLOTS && j->slot < 0 && !e->ep[epi].nactive; s++) {
                if (!e->slot[s].open || e->slot[s].epi != epi || e->slot[s].urb) continue;
                j->slot = (int)s;
                e->slot[s].reserved = true;
            }
            e->ep[epi].halting = true;
        }
        u->state = U_CONTROL;
        e->ctrl_active = u;
        if (j->kind == JOB_SET_CONFIG || j->kind == JOB_SET_INTERFACE) {
            quiesce(e);
            if (e->nactive) return; /* dispatched once the stopped transfers are reaped */
        }
        dispatch_job(e);
    }
}

void engine_job_run(struct engine *e)
{
    struct job *j = &e->job;
    const struct backend_ops *ops = e->be->ops;
    switch (j->kind) {
    case JOB_CONTROL:
        j->result = ops->control(e->h, j->setup, j->data, &j->actual);
        break;
    case JOB_CLEAR_HALT:
        j->result = ops->clear_halt(e->h, j->slot, j->ep);
        break;
    case JOB_SET_CONFIG:
        j->result = ops->set_config(e->h, j->value);
        if (!j->result) j->result = ops->refresh(e->h, &j->info);
        break;
    case JOB_SET_INTERFACE:
        j->result = ops->set_interface(e->h, j->iface, j->alt);
        break;
    }
}

int engine_job_done(struct engine *e, struct usb_dev_info *info)
{
    struct job *j = &e->job;
    struct urb *u = e->ctrl_active;
    int result = j->result;
    j->running = false;
    e->ctrl_active = NULL;
    e->quiescing = false;
    switch (j->kind) {
    case JOB_CLEAR_HALT:
        e->ep[epi_of(j->ep)].halting = false;
        if (j->slot >= 0) e->slot[j->slot].reserved = false;
        break;
    case JOB_SET_CONFIG:
        if (!result) {
            if (!j->info.config || usb_config_parse(j->info.config, j->info.config_len, e->cfg))
                result = -LX_EPIPE;
            memset(e->alt, 0, sizeof(e->alt));
        }
        if (!result) {
            /* refresh reads the device; what the system knows around it was settled before the claim. */
            j->info.noperm = info->noperm;
            j->info.uplink = info->uplink;
            j->info.mounted = info->mounted;
            usb_info_free(info);
            *info = j->info;
            memset(&j->info, 0, sizeof(j->info));
        } else {
            usb_info_free(&j->info);
        }
        break;
    case JOB_SET_INTERFACE:
        if (!result) e->alt[j->iface] = j->alt;
        break;
    case JOB_CONTROL:
        break;
    }
    if (u) {
        /* A control transfer in flight when unlinked counts as cancelled. */
        uint32_t actual = result ? 0 : (j->kind == JOB_CONTROL ? j->actual : u->len);
        if (actual > u->len) actual = u->len;
        complete(e, u, result == -EBUSY ? -LX_ENODEV : result, actual, u->unlinked);
    }
    if (result == -LX_ENODEV) return -ENODEV;
    if (result == -EBUSY) return -EBUSY;
    pump(e);
    return 0;
}

static void pump(struct engine *e)
{
    if (e->dead) return;
    if (e->quiescing) {
        if (!e->nactive && e->ctrl_active && !e->job.running) dispatch_job(e);
        return;
    }
    start_control(e);
    for (unsigned k = 0; k < EPQ_COUNT; k++)
        start_endpoint(e, (e->next_epi + k) % EPQ_COUNT);
    e->next_epi = (e->next_epi + 1) % EPQ_COUNT;
}

/* ---- commands ------------------------------------------------------------------------------------------- */

static int check_iso(struct urb *u, const struct usb_ep_desc *d)
{
    uint64_t total = 0;
    for (uint32_t i = 0; i < u->npackets; i++) {
        struct usbip_iso p;
        usbip_get_iso(u->iso + i * USBIP_ISO_LEN, &p);
        if (p.offset > u->len || p.length > u->len - p.offset || p.length > d->max_packet) return -LX_EINVAL;
        total += p.length;
        u->foff[i] = p.offset;
        u->flen[i] = p.length;
    }
    return total > u->len ? -LX_EINVAL : 0;
}

void engine_submit(struct engine *e, struct urb *u, const struct usbip_cmd *cmd)
{
    u->seqnum = cmd->seqnum;
    u->flags = cmd->transfer_flags;
    u->order = e->order++;
    memcpy(u->setup, cmd->setup, 8);
    bool in = cmd->direction == USBIP_DIR_IN;
    int status = 0;
    const struct usb_ep_desc *d = NULL;
    if (e->dead) {
        status = -LX_ENODEV;
    } else if (cmd->ep > 15 || cmd->direction > 1) {
        status = -LX_EINVAL;
    } else if (!cmd->ep) {
        uint32_t wlen = (uint32_t)(u->setup[6] | (u->setup[7] << 8));
        if (u->npackets || u->len > URB_MAX_CONTROL_LEN || (wlen && u->len && in != !!(u->setup[0] & 0x80))) {
            status = -LX_EINVAL;
        } else if (wlen > u->len) {
            u->setup[6] = (uint8_t)u->len;
            u->setup[7] = (uint8_t)(u->len >> 8);
        }
    } else {
        u->ep = (uint8_t)(cmd->ep | (in ? 0x80 : 0));
        d = usb_config_ep(e->cfg, e->alt, u->ep);
        if (!d)
            status = -LX_ENOENT;
        else if ((d->attr & 3) == 0 || ((d->attr & 3) == 1) != (u->npackets != 0))
            status = -LX_EINVAL;
        else if (u->npackets)
            status = check_iso(u, d);
    }
    if (status) {
        engine_refuse(e, u->seqnum, status, u->iso, u->npackets);
        engine_put(e, u);
        return;
    }
    u->state = U_QUEUED;
    if (!u->ep) {
        q_push(&e->ctrl_head, &e->ctrl_tail, u);
        pump(e);
    } else {
        unsigned epi = epi_of(u->ep);
        q_push(&e->ep[epi].head, &e->ep[epi].tail, u);
        start_endpoint(e, epi);
    }
}

void engine_unlink(struct engine *e, uint32_t seqnum, uint32_t victim)
{
    struct urb *u = NULL;
    for (unsigned i = 0; i < e->nrec && !u; i++) {
        struct urb *r = e->rec[i];
        if ((r->state == U_QUEUED || r->state == U_ACTIVE || r->state == U_CONTROL) && !r->dead && !r->unlinked &&
            r->seqnum == victim)
            u = r;
    }
    if (!u) { /* already answered */
        reply_unlink(e, seqnum, 0);
        return;
    }
    u->unlinked = true;
    u->unlink_seq = seqnum;
    if (u->state == U_QUEUED) {
        if (u->ep) {
            struct epq *q = &e->ep[epi_of(u->ep)];
            q_remove(&q->head, &q->tail, u);
        } else {
            q_remove(&e->ctrl_head, &e->ctrl_tail, u);
        }
        complete(e, u, -LX_ECONNRESET, 0, true);
        pump(e);
    } else if (u->state == U_ACTIVE) {
        u->requeue = false;
        stop_slot(e, u);
    }
}

int engine_reap(struct engine *e)
{
    unsigned s;
    int rc;
    while ((rc = e->be->ops->reap(e->h, &s)) == 1) {
        if (s >= UB_MAX_SLOTS || !e->slot[s].urb) continue;
        struct urb *u = e->slot[s].urb;
        e->slot[s].urb = NULL;
        e->ep[e->slot[s].epi].nactive--;
        e->nactive--;
        int status = u->x.status;
        bool cancelled = status == -LX_ECONNRESET;
        if (cancelled && u->requeue && !u->unlinked && !u->dead) {
            u->requeue = false;
            q_requeue(&e->ep[e->slot[s].epi], u);
            continue;
        }
        /* A cancellation nobody asked for is the device going away. */
        if (cancelled && !u->unlinked && !u->dead) status = -LX_ENODEV;
        uint32_t actual = u->x.actual > u->len ? u->len : u->x.actual;
        if (!status && (u->ep & 0x80) && !u->npackets && (u->flags & USBIP_URB_SHORT_NOT_OK) && actual < u->len)
            status = -LX_EREMOTEIO;
        complete(e, u, status, actual, cancelled);
        if (status == -LX_ENODEV) rc = -ENODEV;
        if (rc == -ENODEV) break;
    }
    if (rc == -ENODEV) return -ENODEV;
    pump(e);
    return 0;
}

bool engine_has_active(const struct engine *e) { return e->nactive != 0; }
bool engine_job_running(const struct engine *e) { return e->job.running; }

/* ---- lifetime ------------------------------------------------------------------------------------------- */

struct engine *engine_new(struct backend *be, void *handle, const struct usb_dev_info *info,
                          const struct engine_ops *ops, void *ctx)
{
    struct engine *e = calloc(1, sizeof(*e));
    if (!e) return NULL;
    e->be = be;
    e->h = handle;
    e->ops = ops;
    e->ctx = ctx;
    e->cfg = calloc(1, sizeof(*e->cfg));
    if (!e->cfg || (info->config && usb_config_parse(info->config, info->config_len, e->cfg))) {
        free(e->cfg);
        free(e);
        return NULL;
    }
    return e;
}

void engine_free(struct engine *e)
{
    if (!e) return;
    for (unsigned s = 0; s < UB_MAX_SLOTS; s++)
        e->slot[s].urb = NULL;
    for (unsigned i = 0; i < e->nrec; i++) {
        struct urb *u = e->rec[i];
        if (u->buf) free(u->buf);
        free(u->iso);
        free(u->flen);
        free(u->foff);
        free(u);
    }
    cache_drop(e);
    usb_info_free(&e->job.info);
    free(e->cfg);
    free(e);
}

/* Forget every queued URB, and stop the ones in flight. */
static void discard(struct engine *e, int status)
{
    for (unsigned i = 0; i < e->nrec; i++) {
        struct urb *u = e->rec[i];
        if (u->state != U_QUEUED && u->state != U_ACTIVE && u->state != U_CONTROL) continue;
        if (status && !u->dead) {
            if (u->unlinked)
                reply_unlink(e, u->unlink_seq, -LX_ECONNRESET);
            else
                engine_refuse(e, u->seqnum, status, u->iso, u->npackets);
        }
        u->dead = true;
        u->requeue = false;
        if (u->state == U_ACTIVE && !status) stop_slot(e, u);
        if (u->state == U_QUEUED) {
            if (u->ep) {
                struct epq *q = &e->ep[epi_of(u->ep)];
                q_remove(&q->head, &q->tail, u);
            } else {
                q_remove(&e->ctrl_head, &e->ctrl_tail, u);
            }
            engine_put(e, u);
        }
    }
}

/* Queue a request of our own, ahead of anything a later importer sends; nobody is answered. */
static void internal_request(struct engine *e, uint8_t type, uint8_t request, uint16_t index)
{
    struct urb *u = engine_get(e, 0, 0);
    if (!u) return;
    memset(u->setup, 0, 8);
    u->setup[0] = type;
    u->setup[1] = request;
    u->setup[4] = (uint8_t)index;
    u->setup[5] = (uint8_t)(index >> 8);
    u->dead = true;
    u->order = e->order++;
    u->state = U_QUEUED;
    q_push(&e->ctrl_head, &e->ctrl_tail, u);
}

void engine_restore(struct engine *e)
{
    if (e->dead) return;
    for (unsigned i = 0; i < e->cfg->nifaces; i++) {
        const struct usb_alt *a = usb_config_alt(e->cfg, i, e->alt[i]);
        if (e->alt[i] && a) internal_request(e, 0x01, 11, a->number); /* SET_INTERFACE 0 */
        a = usb_config_alt(e->cfg, i, 0);
        if (!a || a->cls != 8 || a->proto != 0x50) continue;
        /* A driver detached in the middle of a command leaves the device expecting data: it refuses the next
         * command block, and an importer's port reset never reaches it. Bulk-Only Reset Recovery does. */
        internal_request(e, 0x21, 0xff, a->number);
        for (unsigned k = a->first_ep; k < (unsigned)a->first_ep + a->num_eps; k++)
            if ((e->cfg->ep[k].attr & 3) == 2) internal_request(e, 0x02, 1, e->cfg->ep[k].addr);
    }
    pump(e);
}

void engine_client_gone(struct engine *e)
{
    discard(e, 0);
    engine_restore(e);
}

void engine_abort(struct engine *e, int status)
{
    e->dead = true;
    discard(e, status);
}
