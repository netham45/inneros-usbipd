/* SPDX-License-Identifier: GPL-3.0-or-later */
/* USB/IP connections: any number of DEVLIST requests, then IMPORT and the URB stream of one imported device. */
#include "server.h"
#include "usbip.h"
#include "util.h"

#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

#define BACKLOG_MAX 512                /* queued replies before new commands are left in the socket */
#define PAYLOAD_MAX (16u << 20)        /* larger lengths are a broken stream, not a big transfer */
#define OP_TIMEOUT_MS 10000
#define LINGER_MS 2000
#define READS_PER_WAKE 256

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

enum cstate { C_OP, C_BUSID, C_HDR, C_DATA, C_ISO, C_SKIP, C_SKIP_ISO, C_LINGER };

struct conn {
    int fd;
    enum cstate st;
    bool broken, shut;
    uint32_t term;      /* which core: its start in seconds of uptime, 0 for one that does not say */
    struct device *dev; /* set while this connection imports it */
    uint64_t deadline;

    uint8_t *dst;
    uint32_t need, got;
    uint8_t hdr[USBIP_HDR_LEN];
    struct usbip_cmd cmd;
    struct urb *urb;
    uint32_t data_len, npackets, skip;
    uint8_t scratch[URB_MAX_ISO_PACKETS * USBIP_ISO_LEN];

    struct msg *head, *tail;
    size_t off; /* bytes of head already sent */
    unsigned backlog;
};

static void expect(struct conn *c, enum cstate st, void *dst, uint32_t need)
{
    c->st = st;
    c->dst = dst;
    c->need = need;
    c->got = 0;
}

static void start_linger(struct conn *c)
{
    expect(c, C_LINGER, c->scratch, sizeof(c->scratch));
    c->deadline = now_ms() + LINGER_MS;
}

void conn_reply(struct conn *c, struct msg *m)
{
    m->next = NULL;
    if (c->tail)
        c->tail->next = m;
    else
        c->head = m;
    c->tail = m;
    c->backlog++;
}

static struct msg *pop_reply(struct conn *c)
{
    struct msg *m = c->head;
    c->head = m->next;
    if (!c->head) c->tail = NULL;
    c->backlog--;
    c->off = 0;
    return m;
}

static void drop_replies(struct conn *c)
{
    while (c->head) {
        struct msg *m = pop_reply(c);
        m->sent(m);
    }
}

/* ---- operation replies ----------------------------------------------------------------------------------- */

static void free_op(struct msg *m) { free(m); }

/* A reply that carries its own bytes behind the header. */
static struct msg *op_msg(size_t len, uint8_t **body)
{
    struct msg *m = calloc(1, sizeof(*m) + len);
    if (!m) return NULL;
    *body = (uint8_t *)(m + 1);
    m->data = *body;
    m->data_len = (uint32_t)len;
    m->sent = free_op;
    return m;
}

static void put_device(uint8_t *p, const struct usb_dev_info *i)
{
    char path[64];
    snprintf(path, sizeof(path), "/sys/devices/usbipd/%s", i->slot);
    struct usbip_devrec r = {
        .path = path, .busid = i->slot, .busnum = i->bus, .devnum = i->index, .speed = i->speed,
        .vid = i->vid, .pid = i->pid, .bcd = i->bcd, .cls = i->cls, .subcls = i->subcls, .proto = i->proto,
        .config_value = i->config_value, .num_configs = i->num_configs, .num_ifaces = (uint8_t)i->nifaces,
    };
    usbip_put_devrec(p, &r);
}

static bool listed(const struct device *d)
{
    return d->used && !d->gone && (d->state == EXP_EXPORTED || d->state == EXP_IMPORTED);
}

static void reply_devlist(struct server *s, struct conn *c)
{
    size_t len = USBIP_OP_LEN + 4;
    uint32_t count = 0;
    for (unsigned i = 0; i < MAX_DEVICES; i++) {
        if (!listed(&s->dev[i])) continue;
        len += USBIP_DEV_LEN + (size_t)s->dev[i].info.nifaces * USBIP_IFACE_LEN;
        count++;
    }
    uint8_t *p;
    struct msg *m = op_msg(len, &p);
    if (!m) {
        c->broken = true;
        return;
    }
    usbip_put_op(p, OP_REP_DEVLIST, 0);
    be32_put(p + USBIP_OP_LEN, count);
    p += USBIP_OP_LEN + 4;
    for (unsigned i = 0; i < MAX_DEVICES; i++) {
        const struct device *d = &s->dev[i];
        if (!listed(d)) continue;
        put_device(p, &d->info);
        p += USBIP_DEV_LEN;
        for (unsigned k = 0; k < d->info.nifaces; k++, p += USBIP_IFACE_LEN) {
            p[0] = d->info.iface[k].cls;
            p[1] = d->info.iface[k].subcls;
            p[2] = d->info.iface[k].proto;
            p[3] = 0;
        }
    }
    conn_reply(c, m);
}

static void handle_import(struct server *s, struct conn *c)
{
    char busid[USBIP_BUSID_LEN + 1];
    memcpy(busid, c->hdr, USBIP_BUSID_LEN);
    busid[USBIP_BUSID_LEN] = 0;
    struct device *d = devices_by_busid(s, busid);
    bool ok = c->term >= s->term && d && d->state == EXP_EXPORTED && d->eng && !d->importer;
    uint8_t *p;
    struct msg *m = op_msg(ok ? USBIP_OP_LEN + USBIP_DEV_LEN : USBIP_OP_LEN, &p);
    if (!m) {
        c->broken = true;
        return;
    }
    usbip_put_op(p, OP_REP_IMPORT, ok ? 0 : 1);
    conn_reply(c, m);
    if (!ok) {
        start_linger(c);
        return;
    }
    put_device(p + USBIP_OP_LEN, &d->info);
    c->dev = d;
    c->deadline = 0;
    d->importer = c;
    d->state = EXP_IMPORTED;
    expect(c, C_HDR, c->hdr, USBIP_HDR_LEN);
}

/* ---- the URB stream -------------------------------------------------------------------------------------- */

static void finish_submit(struct conn *c)
{
    if (c->urb) {
        engine_submit(c->dev->eng, c->urb, &c->cmd);
        c->urb = NULL;
    }
    expect(c, C_HDR, c->hdr, USBIP_HDR_LEN);
}

static void skip_more(struct conn *c)
{
    uint32_t n = c->skip < sizeof(c->scratch) ? c->skip : (uint32_t)sizeof(c->scratch);
    c->skip -= n;
    expect(c, C_SKIP, c->scratch, n);
}

static void handle_header(struct conn *c)
{
    struct device *d = c->dev;
    struct usbip_cmd *cmd = &c->cmd;
    usbip_get_cmd(c->hdr, cmd);
    if (cmd->devid != ((uint32_t)d->info.bus << 16 | d->info.index)) {
        c->broken = true;
        return;
    }
    if (cmd->command == USBIP_CMD_UNLINK) {
        engine_unlink(d->eng, cmd->seqnum, cmd->unlink_seqnum);
        expect(c, C_HDR, c->hdr, USBIP_HDR_LEN);
        return;
    }
    uint32_t np = cmd->number_of_packets == USBIP_NO_ISO ? 0 : cmd->number_of_packets;
    if (cmd->command != USBIP_CMD_SUBMIT || np > URB_MAX_ISO_PACKETS || cmd->transfer_buffer_length > PAYLOAD_MAX) {
        c->broken = true;
        return;
    }
    c->data_len = cmd->direction == USBIP_DIR_OUT ? cmd->transfer_buffer_length : 0;
    c->npackets = np;
    c->urb = NULL;
    if (cmd->transfer_buffer_length <= URB_MAX_LEN) c->urb = engine_get(d->eng, cmd->transfer_buffer_length, np);
    if (c->urb) {
        expect(c, C_DATA, urb_data(c->urb), c->data_len);
    } else {
        /* Past the limits: take the payload off the stream and answer with an error. */
        c->skip = c->data_len;
        skip_more(c);
    }
}

/* A core that would not stop can still run beside the one started after it, and connects again whenever it loses a device. The newer one gets the
 * devices: the older one's imports end here, and it gets no other. */
static void new_core(struct server *s, uint32_t term)
{
    s->term = term;
    for (unsigned i = 0; i < MAX_CONNS; i++) {
        struct conn *c = s->conns[i];
        if (!c || !c->dev || c->term >= term) continue;
        struct device *d = c->dev;
        logmsg("%s goes to a newer core", d->info.slot);
        conn_detach(s, c);
        devices_importer_gone(d);
    }
}

static void dispatch(struct server *s, struct conn *c)
{
    switch (c->st) {
    case C_OP: {
        uint16_t version = be16_get(c->hdr), code = be16_get(c->hdr + 2);
        c->term = be32_get(c->hdr + 4);
        if (version == USBIP_VERSION && c->term > s->term) new_core(s, c->term);
        if (version != USBIP_VERSION) {
            c->broken = true;
        } else if (code == OP_REQ_DEVLIST) {
            /* The connection stays for the next request: the core asks twice a second. Others close after one. */
            reply_devlist(s, c);
            c->deadline = now_ms() + OP_TIMEOUT_MS;
            expect(c, C_OP, c->hdr, USBIP_OP_LEN);
        } else if (code == OP_REQ_IMPORT) {
            expect(c, C_BUSID, c->hdr, USBIP_BUSID_LEN);
        } else {
            c->broken = true;
        }
        break;
    }
    case C_BUSID:
        handle_import(s, c);
        break;
    case C_HDR:
        handle_header(c);
        break;
    case C_DATA:
        expect(c, C_ISO, c->npackets ? urb_iso(c->urb) : c->scratch, c->npackets * USBIP_ISO_LEN);
        break;
    case C_ISO:
        finish_submit(c);
        break;
    case C_SKIP:
        if (c->skip)
            skip_more(c);
        else
            expect(c, C_SKIP_ISO, c->scratch, c->npackets * USBIP_ISO_LEN);
        break;
    case C_SKIP_ISO:
        engine_refuse(c->dev->eng, c->cmd.seqnum,
                      c->cmd.transfer_buffer_length > URB_MAX_LEN ? -LX_EMSGSIZE : -LX_ENOMEM, c->scratch,
                      c->npackets);
        expect(c, C_HDR, c->hdr, USBIP_HDR_LEN);
        break;
    case C_LINGER:
        c->got = 0;
        break;
    }
}

static void conn_read(struct server *s, struct conn *c)
{
    for (unsigned reads = 0; reads < READS_PER_WAKE && !c->broken; reads++) {
        while (!c->broken && c->got == c->need && c->st != C_LINGER)
            dispatch(s, c);
        if (c->broken || c->backlog > BACKLOG_MAX) return;
        ssize_t n = recv(c->fd, c->dst + c->got, c->need - c->got, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK) c->broken = true;
            return;
        }
        if (!n) {
            c->broken = true;
            return;
        }
        c->got += (uint32_t)n;
        if (c->st == C_LINGER) c->got = 0;
    }
    /* Run what is complete even when the read budget ran out. */
    while (!c->broken && c->got == c->need && c->st != C_LINGER)
        dispatch(s, c);
}

void conn_flush(struct server *s, struct conn *c)
{
    (void)s;
    while (c->head && !c->broken) {
        struct msg *m = c->head;
        struct iovec iov[3];
        int n = 0;
        size_t skip = c->off, total = 0;
        const struct {
            const uint8_t *p;
            size_t len;
        } part[3] = { { m->hdr, m->hdr_len }, { m->data, m->data_len }, { m->tail, m->tail_len } };
        for (int i = 0; i < 3; i++) {
            total += part[i].len;
            if (skip >= part[i].len) {
                skip -= part[i].len;
                continue;
            }
            iov[n].iov_base = (void *)(uintptr_t)(part[i].p + skip);
            iov[n++].iov_len = part[i].len - skip;
            skip = 0;
        }
        struct msghdr mh = { .msg_iov = iov, .msg_iovlen = n };
        ssize_t sent = n ? sendmsg(c->fd, &mh, MSG_NOSIGNAL) : 0;
        if (sent < 0) {
            if (errno == EINTR) continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK) c->broken = true;
            return;
        }
        c->off += (size_t)sent;
        if (c->off < total) return;
        pop_reply(c);
        m->sent(m);
    }
    if (c->st == C_LINGER && !c->head && !c->shut) {
        c->shut = true;
        shutdown(c->fd, SHUT_WR);
    }
}

static void destroy(struct server *s, unsigned i)
{
    struct conn *c = s->conns[i];
    drop_replies(c);
    if (c->urb) engine_put(c->dev->eng, c->urb);
    c->urb = NULL;
    if (c->dev) devices_importer_gone(c->dev);
    close(c->fd);
    free(c);
    s->conns[i] = NULL;
}

void conn_detach(struct server *s, struct conn *c)
{
    conn_flush(s, c);
    if (c->head) c->broken = true; /* a half-written reply cannot be completed once its buffer is gone */
    drop_replies(c);
    if (c->urb) engine_put(c->dev->eng, c->urb);
    c->urb = NULL;
    if (c->dev) c->dev->importer = NULL;
    c->dev = NULL;
    start_linger(c);
}

uint64_t conn_prepare(struct conn *c, struct pollfd *p)
{
    p->fd = c->fd;
    p->events = (short)((c->backlog <= BACKLOG_MAX ? POLLIN : 0) | (c->head ? POLLOUT : 0));
    p->revents = 0;
    return c->broken ? 1 : c->deadline;
}

void conn_io(struct server *s, struct conn *c, short revents, uint64_t now)
{
    if (revents & (POLLERR | POLLNVAL)) c->broken = true;
    if (!c->broken && (revents & (POLLIN | POLLHUP))) conn_read(s, c);
    if (!c->broken) conn_flush(s, c);
    if (c->deadline && now >= c->deadline) c->broken = true;
    if (!c->broken) return;
    for (unsigned i = 0; i < MAX_CONNS; i++) {
        if (s->conns[i] != c) continue;
        destroy(s, i);
        return;
    }
}

void conns_accept(struct server *s)
{
    for (;;) {
        int fd = accept(s->usbip_listener, NULL, NULL);
        if (fd < 0) return;
        unsigned i = 0;
        while (i < MAX_CONNS && s->conns[i])
            i++;
        struct conn *c = i < MAX_CONNS ? calloc(1, sizeof(*c)) : NULL;
        if (!c || set_nonblocking(fd)) {
            free(c);
            close(fd);
            continue;
        }
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
#ifdef SO_NOSIGPIPE
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
        c->fd = fd;
        c->deadline = now_ms() + OP_TIMEOUT_MS;
        expect(c, C_OP, c->hdr, USBIP_OP_LEN);
        s->conns[i] = c;
    }
}

void conns_close_all(struct server *s)
{
    for (unsigned i = 0; i < MAX_CONNS; i++)
        if (s->conns[i]) destroy(s, i);
}
