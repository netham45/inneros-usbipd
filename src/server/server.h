/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The daemon: one poll() loop owning every socket and device, and a few threads for calls that block. */
#ifndef USBIPD_SERVER_H
#define USBIPD_SERVER_H

#include "backend.h"
#include "exclude.h"
#include "export.h"
#include "json.h"
#include "rules.h"
#include "urb.h"

#include <poll.h>

#define MAX_DEVICES 64
#define MAX_CONNS 32 /* the core's 16 imports and its list connection, with room for the manager and test clients */

struct server_config {
    uint16_t usbip_port, control_port;
    uint32_t control_wait_ms; /* exit when no controller connected by then; 0 never */
    bool export_all;          /* start with a running session and a rule matching everything (fake backend) */
};

/* ---- workers --------------------------------------------------------------------------------------------- */

struct task {
    struct task *next;
    void (*run)(struct task *t);  /* on a worker */
    void (*done)(struct task *t); /* on the main loop */
};

struct workers;
struct workers *workers_start(unsigned n);
void workers_submit(struct workers *w, struct task *t);
int workers_fd(const struct workers *w);
void workers_drain(struct workers *w);
void workers_stop(struct workers *w);

/* ---- devices --------------------------------------------------------------------------------------------- */

struct conn;
struct server;

enum dev_task { TASK_NONE, TASK_CLAIM, TASK_RELEASE, TASK_ENGINE };

struct device {
    struct server *srv;
    bool used;
    bool gone; /* unplugged; the entry lives until its claim is released */
    bool seen;
    struct ub_node node;
    struct usb_dev_info info;
    uint32_t driver_sig;
    uint64_t sig_since;
    enum exp_state state;
    struct excl_verdict verdict;
    struct rule_match match;
    char error[160];
    void *handle;
    struct engine *eng;
    struct conn *importer;
    unsigned slots_held;

    struct task task; /* at most one blocking call per device */
    enum dev_task running;
    bool release_wanted;
    void *claimed; /* result of a claim */
    int claim_rc;
    unsigned claim_tries;    /* refused claims in a row */
    char claim_err[160];
};

struct control {
    int listener, fd;
    char *in;
    size_t in_len;
    struct sbuf out;
    size_t out_off;
    bool had_controller;
};

struct server {
    struct server_config cfg;
    struct backend *be;
    struct workers *workers;
    int usbip_listener;
    struct conn *conns[MAX_CONNS];
    struct control control;
    struct device dev[MAX_DEVICES];
    struct rule_set rules;
    uint32_t term;  /* of the newest core that has asked: the devices are its alone */
    bool session_active;
    bool dirty;     /* devices need converging */
    bool quitting;
    bool radio_seen;        /* the system's own radio has been identified (exclude.h); stays set */
    uint32_t radio_log_sig; /* the devices last named while it was not */
    uint64_t next_scan, last_scan, last_status, control_deadline, quit_deadline;
};

int server_run(struct backend *be, const struct server_config *cfg);
void server_quit(struct server *s);

void devices_scan(struct server *s);
void devices_converge(struct server *s);
void devices_apply_rules(struct server *s, const struct rule_set *set, bool session_active);
void devices_rescan(struct server *s);
/* The "mode".."exclusions" members of the status reply, without braces. */
void devices_status(struct server *s, struct sbuf *out);
struct device *devices_by_busid(struct server *s, const char *busid);
void devices_gone(struct server *s, struct device *d);
/* Reap completions; revents are those of the device's fd, 0 when it has none. */
void devices_io(struct server *s, struct device *d, short revents);
/* The importer's connection is closed. */
void devices_importer_gone(struct device *d);
bool devices_idle(const struct server *s); /* nothing claimed and no task running */

/* ---- connections ----------------------------------------------------------------------------------------- */

void conns_accept(struct server *s);
/* Add this connection's poll entry; returns a deadline in ms, or 0. */
uint64_t conn_prepare(struct conn *c, struct pollfd *p);
void conn_io(struct server *s, struct conn *c, short revents, uint64_t now);
void conn_flush(struct server *s, struct conn *c);
void conn_reply(struct conn *c, struct msg *m);
/* Send what can be sent and close; the device no longer belongs to this connection afterwards. */
void conn_detach(struct server *s, struct conn *c);
void conns_close_all(struct server *s);

/* ---- controller ------------------------------------------------------------------------------------------ */

void control_accept(struct server *s);
void control_io(struct server *s, short revents);
void control_flush(struct server *s);
void control_close(struct server *s);

int listen_loopback(uint16_t port);
int set_nonblocking(int fd);

#endif
