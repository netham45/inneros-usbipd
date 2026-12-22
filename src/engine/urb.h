/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The URB engine of one claimed device: it takes USB/IP submit and unlink commands, keeps the per-endpoint
 * queues, runs them on the backend's transfer slots, and produces the replies.
 *
 * Bounds (plan 5.2): at most URB_MAX_RECORDS URBs and URB_MAX_PENDING bytes held at once, at most UB_MAX_SLOTS
 * transfers in flight, one control transfer at a time. Buffers are cached, so a steady stream allocates
 * nothing per URB.
 */
#ifndef USBIPD_URB_H
#define USBIPD_URB_H

#include "backend.h"
#include "usbip.h"

#define URB_MAX_RECORDS 256
#define URB_MAX_PENDING (8u << 20)
#define URB_MAX_LEN (1u << 20)
#define URB_MAX_CONTROL_LEN 65535u
#define URB_MAX_ISO_PACKETS 1024u

/* A reply waiting to be written to the importer. */
struct msg {
    struct msg *next;
    uint8_t hdr[USBIP_HDR_LEN];
    uint32_t hdr_len;
    const uint8_t *data;
    uint32_t data_len;
    const uint8_t *tail;
    uint32_t tail_len;
    void (*sent)(struct msg *m); /* releases the message and what it points at */
};

struct engine;
struct urb;

struct engine_ops {
    void (*reply)(void *ctx, struct msg *m);
    /* Call engine_job_run on a worker, then engine_job_done on the main loop. */
    void (*job)(void *ctx, struct engine *e);
};

/* info describes the claimed device; its configuration is copied. */
struct engine *engine_new(struct backend *be, void *handle, const struct usb_dev_info *info,
                          const struct engine_ops *ops, void *ctx);
/* Requires no job in flight and no message of this engine still queued. */
void engine_free(struct engine *e);

/* A record with room for len transfer bytes and npackets isochronous descriptors, or NULL at the limits.
 * The caller fills urb_data() (OUT) and urb_iso() (wire format), then submits or puts it back. */
struct urb *engine_get(struct engine *e, uint32_t len, uint32_t npackets);
uint8_t *urb_data(struct urb *u);
uint8_t *urb_iso(struct urb *u);
void engine_put(struct engine *e, struct urb *u);
void engine_submit(struct engine *e, struct urb *u, const struct usbip_cmd *cmd);
/* Answer a submit that was not run, echoing its npackets isochronous descriptors with the status. */
void engine_refuse(struct engine *e, uint32_t seqnum, int status, const uint8_t *iso, uint32_t npackets);
void engine_unlink(struct engine *e, uint32_t seqnum, uint32_t victim);

/* Collect completions. 0, or -ENODEV. */
int engine_reap(struct engine *e);
bool engine_has_active(const struct engine *e);
bool engine_job_running(const struct engine *e);
void engine_job_run(struct engine *e);
/* 0, -ENODEV (device gone) or -EBUSY (claim lost). After a configuration change info is replaced with the new
 * description of the device. */
int engine_job_done(struct engine *e, struct usb_dev_info *info);

/* Put the device in the state an importer expects: default alternate settings, and Bulk-Only mass storage out
 * of whatever command its previous user abandoned. Call once on a new engine. */
void engine_restore(struct engine *e);
/* The importer went away: drop its URBs without replies and restore the device. */
void engine_client_gone(struct engine *e);
/* The device is being taken away: answer every outstanding URB with status; later submits get -ENODEV. */
void engine_abort(struct engine *e, int status);

#endif
