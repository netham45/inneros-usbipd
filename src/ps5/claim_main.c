/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * usbipd-claim: the first claim on a console (plan phase P7), bounded. It takes one named device for a fixed
 * time, counts the interrupt reports it sends, and gives it back. It needs no rules, no controller and no
 * network: a log client on port USBIPD_LIST_PORT may connect or drop at any time without changing anything.
 *
 *   usbipd-claim [SLOT VID:PID [SECONDS]]     without arguments, the device named at build time
 *
 * The device is given back when the time is up, on SIGINT, SIGTERM, SIGHUP and SIGQUIT, when it is unplugged
 * and on any failure. If the process dies instead (a crash, kill -9, or the backstop alarm), the PS5 kernel is
 * expected to release the claim on exit. Key codes are never logged, only report counts.
 */
#include "control.h"
#include "exclude.h"
#include "json.h"
#include "ps5_env.h"
#include "ugen.h"
#include "util.h"
#ifdef USBIPD_SONY
#include "sony.h"
#else
#include "freebsd.h"
#endif

#include <sys/socket.h>

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef CLAIM_SLOT
#define CLAIM_SLOT ""
#define CLAIM_ID ""
#endif

#define COUNTDOWN_S 10
#define HOLD_S 20
#define HOLD_MAX_S 30
#define BACKSTOP_S 15 /* past the hold, the process is killed rather than keep a claim */
#define LOG_WAIT_S 20
#define MAX_NODES 64
#define MAX_IN 4
#define REPORT_MAX 1024

static volatile sig_atomic_t stopped;
static void on_signal(int sig) { stopped = sig; }

/* ---- the log: stdout, and replayed to whoever is connected ------------------------------------------------ */

static struct sbuf text;
static int listener = -1, client = -1;
static size_t sent;

static void pump(void)
{
    if (client < 0 && listener >= 0) {
        client = accept(listener, NULL, NULL);
        if (client >= 0) fcntl(client, F_SETFL, O_NONBLOCK);
        sent = 0;
    }
    while (client >= 0 && sent < text.len) {
        ssize_t n = send(client, text.p + sent, text.len - sent, 0);
        if (n > 0) {
            sent += (size_t)n;
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) break;
        close(client);
        client = -1;
    }
}

static __attribute__((format(printf, 1, 2))) void say(const char *fmt, ...)
{
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    sb_printf(&text, "%s\n", line);
    printf("%s\n", line);
    fflush(stdout);
    pump();
}

static bool listen_log(void)
{
    int one = 1;
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(USBIPD_LIST_PORT) };
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    listener = socket(AF_INET, SOCK_STREAM, 0);
    return listener >= 0 && !setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) &&
           !bind(listener, (struct sockaddr *)&a, sizeof(a)) && !listen(listener, 1) &&
           !fcntl(listener, F_SETFL, O_NONBLOCK);
}

/* ---- the device ------------------------------------------------------------------------------------------ */

/* The named device, if nothing excludes it. info holds its descriptors on success. */
static bool find(struct backend *be, const char *slot, unsigned vid, unsigned pid, struct usb_dev_info *info)
{
    struct ub_node nodes[MAX_NODES];
    int n = be->ops->list(be, nodes, MAX_NODES);
    struct excl_env env = { be->ops->claim_slots, be->ops->ps5_radio, false };
    bool found = false;
    for (int i = 0; i < n; i++) {
        struct usb_dev_info one;
        memset(&one, 0, sizeof(one));
        if (be->ops->probe(be, &nodes[i], &one)) {
            usb_info_free(&one);
            continue;
        }
        if (excl_identifies_radio(&one)) env.radio_seen = true;
        if (!found && !strcmp(one.slot, slot) && one.vid == vid && one.pid == pid) {
            *info = one;
            found = true;
        } else {
            usb_info_free(&one);
        }
    }
    if (!found) {
        say("refused: %04x:%04x is not at %s", vid, pid, slot);
        return false;
    }
    struct excl_verdict v = exclude_check(info, &env, false);
    enum excl_id why = v.hard != EX_NONE ? v.hard : v.block;
    if (why != EX_NONE) say("refused: %s", excl_reason(why));
    return why == EX_NONE;
}

static void drivers(const char *when, const struct usb_dev_info *info)
{
    for (unsigned i = 0; i < info->nifaces; i++)
        say("%s: interface %u class %u/%u/%u driver \"%s\"", when, i, info->iface[i].cls, info->iface[i].subcls,
            info->iface[i].proto, info->iface[i].driver);
}

struct in_ep {
    struct ub_xfer x;
    uint8_t buf[REPORT_MAX];
    uint32_t len, off;
    uint16_t mps;
    uint8_t addr;
    unsigned reports, active; /* active: reports with any byte set, e.g. a key held */
};

static struct in_ep in[MAX_IN];
static struct usb_config config;

static int start(struct backend *be, void *h, unsigned slot)
{
    struct in_ep *e = &in[slot];
    e->len = e->mps;
    e->off = 0;
    e->x = (struct ub_xfer){ .buf = e->buf, .length = e->mps, .nframes = 1, .frame_len = &e->len,
                             .frame_off = &e->off, .flags = UB_SHORT_OK };
    return be->ops->submit(h, slot, &e->x);
}

/* Reads every interrupt IN endpoint of the claimed device until the time is up or something stops it. */
static void hold(struct backend *be, void *h, const struct usb_dev_info *info, unsigned seconds)
{
    unsigned n = 0;
    if (usb_config_parse(info->config, info->config_len, &config)) {
        say("cannot parse the configuration descriptor");
        return;
    }
    for (unsigned a = 0; a < config.nalts; a++) {
        if (config.alt[a].alt) continue;
        for (unsigned k = 0; k < config.alt[a].num_eps && n < MAX_IN; k++) {
            const struct usb_ep_desc *ep = &config.ep[config.alt[a].first_ep + k];
            if (!(ep->addr & 0x80) || (ep->attr & 3) != 3) continue;
            in[n].addr = ep->addr;
            in[n].mps = ep->mps & 0x7ff;
            if (!in[n].mps || in[n].mps > REPORT_MAX) continue;
            int rc = be->ops->ep_open(h, n, ep->addr, in[n].mps, 1);
            if (!rc) rc = start(be, h, n);
            say("endpoint %02x, %u bytes: %s", ep->addr, in[n].mps, rc ? "cannot be read" : "reading");
            if (!rc) n++;
        }
    }
    uint64_t now = now_ms(), end = now + seconds * 1000u, check = now + 1000;
    while (n && !stopped && (now = now_ms()) < end) {
        struct pollfd p = { .fd = be->ops->fd(h), .events = POLLIN };
        poll(&p, 1, 100);
        unsigned slot;
        int rc;
        while ((rc = be->ops->reap(h, &slot)) == 1) {
            struct in_ep *e = &in[slot];
            if (e->x.status) {
                say("endpoint %02x: transfer status %d", e->addr, e->x.status);
                return;
            }
            e->reports++;
            for (uint32_t i = 0; i < e->x.actual; i++)
                if (e->buf[i]) {
                    e->active++;
                    break;
                }
            if (start(be, h, slot)) return;
        }
        if (rc == -ENODEV || (now >= check && be->ops->present(h))) {
            say("the device was unplugged or taken over");
            break;
        }
        if (now >= check) {
            check = now + 1000;
            say("held, %u s left", (unsigned)((end - now) / 1000));
        }
        pump();
    }
    for (unsigned i = 0; i < n; i++)
        say("endpoint %02x: %u reports, %u with a key or button down", in[i].addr, in[i].reports, in[i].active);
}

/* Whether every interface that had a driver has one again, waiting a few seconds for the probe. */
static bool handed_back(struct backend *be, const struct usb_dev_info *before)
{
    for (unsigned attempt = 0; attempt < 50; attempt++) {
        struct ub_node node = { before->bus, before->index };
        struct usb_dev_info after;
        memset(&after, 0, sizeof(after));
        bool all = !be->ops->probe(be, &node, &after) && after.nifaces == before->nifaces;
        for (unsigned i = 0; all && i < before->nifaces; i++)
            if (before->iface[i].driver[0] && !after.iface[i].driver[0]) all = false;
        if (all || attempt == 49) {
            drivers("after", &after);
            usb_info_free(&after);
            return all;
        }
        usb_info_free(&after);
        usleep(100000);
    }
    return false;
}

static void notify(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void notify(const char *fmt, ...)
{
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    ps5_notify(line);
    say("%s", line);
}

static void run(const char *slot, unsigned vid, unsigned pid, unsigned seconds)
{
#ifdef USBIPD_SONY
    if (ps5_set_cap62()) say("could not raise the capability");
    struct backend *be = sony_backend_new();
#else
    struct backend *be = freebsd_backend_new();
#endif
    static struct usb_dev_info info;
    if (!be || !find(be, slot, vid, pid, &info)) return;
    drivers("before", &info);
    notify("USB test: %s at %s is taken for %u s, starting in %u s", info.product, slot, seconds, COUNTDOWN_S);
    for (uint64_t at = now_ms() + COUNTDOWN_S * 1000u; !stopped && now_ms() < at; pump())
        poll(NULL, 0, 100);
    if (stopped) {
        say("stopped before the claim; nothing was taken");
        return;
    }
    alarm(seconds + BACKSTOP_S);
    void *h = NULL;
    char err[160] = "";
    if (be->ops->claim(be, &info, &h, err, sizeof(err))) {
        alarm(0);
        notify("USB test: claim refused, nothing was taken: %s", err);
        return;
    }
    notify("USB test: taken. Press keys now");
    hold(be, h, &info, seconds);
    if (stopped) say("stopped by signal %d", (int)stopped);
    be->ops->release(be, h);
    alarm(0);
    say("released");
    if (handed_back(be, &info))
        notify("USB test: %s is handed back", info.product);
    else
        notify("USB test: %s did NOT come back. Unplug it and plug it in again", info.product);
}

int main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN);
    struct sigaction sa = { .sa_handler = on_signal };
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    sigaction(SIGQUIT, &sa, NULL);
    const char *slot = argc > 2 ? argv[1] : CLAIM_SLOT;
    const char *id = argc > 2 ? argv[2] : CLAIM_ID;
    unsigned seconds = argc > 3 ? (unsigned)strtoul(argv[3], NULL, 10) : HOLD_S;
    if (!seconds || seconds > HOLD_MAX_S) seconds = HOLD_S;
    char *colon;
    unsigned vid = (unsigned)strtoul(id, &colon, 16), pid = *colon == ':' ? (unsigned)strtoul(colon + 1, NULL, 16) : 0;
    /* Without the log nobody could tell what happened: claim nothing. */
    if (!listen_log()) {
        logmsg("cannot listen on %u: %s", USBIPD_LIST_PORT, strerror(errno));
        return 1;
    }
    if (!*slot || !vid)
        say("usage: usbipd-claim SLOT VID:PID [SECONDS]");
    else
        run(slot, vid, pid, seconds);
    say("done");
    stopped = 0; /* another signal ends the wait for a log client */
    for (uint64_t at = now_ms() + LOG_WAIT_S * 1000u;
         !stopped && now_ms() < at && !(client >= 0 && sent == text.len); pump())
        poll(NULL, 0, 100);
    return 0;
}
