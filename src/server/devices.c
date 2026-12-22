/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The device table: enumeration by polling, convergence on the rules, and claim and release. */
#include "server.h"
#include "util.h"

#include <errno.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#define SETTLE_MS 750 /* drivers must have been this stable before a claim, so exclusions by driver apply */
#define CLAIM_TRIES 3 /* a driver busy with a transfer can refuse to detach once */
#define BUSY_RESCAN_MS 100
/* Mass storage driver attach is only the start: the host goes on to probe the disk and may mount it. Detaching
 * in the middle of that leaves the device wedged, and before it the mounted check sees nothing. */
#define STORAGE_SETTLE_MS 5000
#define SCAN_ACTIVE_MS 1000
#define SCAN_IDLE_MS 5000

static struct device *of_task(struct task *t) { return (struct device *)((char *)t - offsetof(struct device, task)); }

static bool claimed(const struct device *d) { return d->handle != NULL; }

static uint32_t driver_signature(const struct usb_dev_info *info)
{
    uint32_t h = 2166136261u;
    for (unsigned i = 0; i < info->nifaces; i++)
        for (const char *p = info->iface[i].driver;; p++) {
            h = (h ^ (uint8_t)*p) * 16777619u;
            if (!*p) break;
        }
    return h;
}

static uint64_t settle_ms(const struct usb_dev_info *info)
{
    for (unsigned i = 0; i < info->nifaces; i++)
        if (info->iface[i].cls == 8) return STORAGE_SETTLE_MS;
    return SETTLE_MS;
}

static struct device *find_node(struct server *s, const struct ub_node *node)
{
    for (unsigned i = 0; i < MAX_DEVICES; i++) {
        struct device *d = &s->dev[i];
        if (d->used && !d->gone && d->node.bus == node->bus && d->node.index == node->index) return d;
    }
    return NULL;
}

struct device *devices_by_busid(struct server *s, const char *busid)
{
    for (unsigned i = 0; i < MAX_DEVICES; i++) {
        struct device *d = &s->dev[i];
        if (d->used && !d->gone && !strcmp(d->info.slot, busid)) return d;
    }
    return NULL;
}

static void forget(struct device *d)
{
    usb_info_free(&d->info);
    memset(d, 0, sizeof(*d));
}

/* ---- engine callbacks ------------------------------------------------------------------------------------ */

static void engine_reply(void *ctx, struct msg *m)
{
    struct device *d = ctx;
    if (d->importer)
        conn_reply(d->importer, m);
    else
        m->sent(m);
}

static void engine_task_run(struct task *t) { engine_job_run(of_task(t)->eng); }

static void start_release(struct server *s, struct device *d);

static void engine_task_done(struct task *t)
{
    struct device *d = of_task(t);
    struct server *s = d->srv;
    d->running = TASK_NONE;
    int rc = engine_job_done(d->eng, &d->info);
    d->slots_held = d->info.nifaces;
    if (rc == -ENODEV) {
        devices_gone(s, d);
    } else if (rc == -EBUSY) {
        snprintf(d->error, sizeof(d->error), "the claim was lost while reconfiguring");
        d->release_wanted = true;
    }
    if (d->used && d->release_wanted) start_release(s, d);
    s->dirty = true;
}

static void engine_job(void *ctx, struct engine *e)
{
    struct device *d = ctx;
    (void)e;
    d->running = TASK_ENGINE;
    d->task.run = engine_task_run;
    d->task.done = engine_task_done;
    workers_submit(d->srv->workers, &d->task);
}

static const struct engine_ops engine_ops = { engine_reply, engine_job };

/* ---- claim and release ----------------------------------------------------------------------------------- */

static void release_run(struct task *t)
{
    struct device *d = of_task(t);
    d->srv->be->ops->release(d->srv->be, d->handle);
}

static void release_done(struct task *t)
{
    struct device *d = of_task(t);
    struct server *s = d->srv;
    d->running = TASK_NONE;
    engine_free(d->eng);
    d->eng = NULL;
    d->handle = NULL;
    d->slots_held = 0;
    d->release_wanted = false;
    if (d->gone) {
        forget(d);
    } else {
        d->state = d->error[0] ? EXP_ERROR : EXP_VISIBLE;
        d->sig_since = now_ms(); /* the host's drivers are attaching again */
        s->next_scan = 0;
    }
    s->dirty = true;
}

/* Detach the importer and hand the device back. Deferred while another call for it is running. */
static void start_release(struct server *s, struct device *d)
{
    if (d->eng) engine_abort(d->eng, -LX_ENODEV);
    if (d->importer) conn_detach(s, d->importer);
    d->state = EXP_RELEASING;
    if (d->running != TASK_NONE) {
        d->release_wanted = true;
        return;
    }
    d->running = TASK_RELEASE;
    d->task.run = release_run;
    d->task.done = release_done;
    workers_submit(s->workers, &d->task);
}

static void claim_run(struct task *t)
{
    struct device *d = of_task(t);
    struct backend *be = d->srv->be;
    d->claim_err[0] = 0;
    d->claim_rc = be->ops->claim(be, &d->info, &d->claimed, d->claim_err, sizeof(d->claim_err));
}

static void claim_done(struct task *t)
{
    struct device *d = of_task(t);
    struct server *s = d->srv;
    d->running = TASK_NONE;
    s->dirty = true;
    if (d->claim_rc) {
        d->slots_held = 0;
        if (d->gone) {
            forget(d);
            return;
        }
        logmsg("%s: claim failed: %s", d->info.slot, d->claim_err);
        if (d->claim_rc == -EBUSY && ++d->claim_tries < CLAIM_TRIES) {
            d->state = EXP_VISIBLE;
            d->sig_since = now_ms() - settle_ms(&d->info) + SETTLE_MS; /* after the short settle time */
            s->next_scan = 0;
            return;
        }
        d->state = EXP_ERROR;
        snprintf(d->error, sizeof(d->error), "%s", d->claim_err);
        return;
    }
    d->claim_tries = 0;
    d->handle = d->claimed;
    for (unsigned i = 0; i < d->info.nifaces; i++)
        d->info.iface[i].driver[0] = 0;
    d->eng = engine_new(s->be, d->handle, &d->info, &engine_ops, d);
    if (!d->eng) {
        snprintf(d->error, sizeof(d->error), "cannot serve this configuration descriptor");
        start_release(s, d);
        return;
    }
    if (d->gone || d->release_wanted || s->quitting) {
        start_release(s, d);
        return;
    }
    d->state = EXP_EXPORTED;
    logmsg("%s: %04x:%04x attached", d->info.slot, d->info.vid, d->info.pid);
    engine_restore(d->eng);
}

static void start_claim(struct server *s, struct device *d)
{
    d->state = EXP_CLAIMING;
    d->slots_held = d->info.nifaces;
    d->running = TASK_CLAIM;
    d->task.run = claim_run;
    d->task.done = claim_done;
    workers_submit(s->workers, &d->task);
}

void devices_gone(struct server *s, struct device *d)
{
    if (d->gone) return;
    d->gone = true;
    s->dirty = true;
    logmsg("%s: unplugged", d->info.slot);
    if (claimed(d)) {
        if (d->state != EXP_RELEASING) start_release(s, d);
    } else if (d->running == TASK_NONE) {
        forget(d);
    }
}

/* ---- enumeration ----------------------------------------------------------------------------------------- */

static void add_or_update(struct server *s, struct device *d, const struct ub_node *node, struct usb_dev_info *info,
                          uint64_t now)
{
    if (d && (d->info.plugtime != info->plugtime || d->info.vid != info->vid || d->info.pid != info->pid ||
              strcmp(d->info.serial, info->serial) || strcmp(d->info.slot, info->slot))) {
        devices_gone(s, d);
        d = NULL;
    }
    uint32_t sig = driver_signature(info);
    if (!d) {
        for (unsigned i = 0; i < MAX_DEVICES && !d; i++)
            if (!s->dev[i].used) d = &s->dev[i];
        if (!d) {
            usb_info_free(info);
            return;
        }
        d->used = true;
        d->srv = s;
        d->node = *node;
        d->state = EXP_VISIBLE;
        d->driver_sig = sig;
        d->sig_since = now;
    } else {
        usb_info_free(&d->info);
        if (sig != d->driver_sig) {
            d->driver_sig = sig;
            d->sig_since = now;
        }
    }
    d->info = *info;
    d->seen = true;
}

/* Note the system's radio when it shows, and say which rule keeps a device from being offered. */
static void note_radio(struct server *s, const struct device *d)
{
    const struct usb_dev_info *i = &d->info;
    if (!excl_is_internal_radio(i, s->be->ops->ps5_radio)) return;
    bool identified = excl_identifies_radio(i);
    if (identified) s->radio_seen = true;
    logmsg("%s: %04x:%04x \"%s %s\" is never offered: %s", i->slot, i->vid, i->pid, i->vendor, i->product,
           identified ? "it is the PS5's Bluetooth radio (model and port match)"
                      : "it cannot be told apart from the PS5's Bluetooth radio (same model or same port)");
}

static void report_missing_radio(struct server *s)
{
    if (!s->be->ops->ps5_radio || s->radio_seen) return;
    char seen[1024] = "";
    size_t n = 0;
    uint32_t sig = 2166136261u;
    for (unsigned i = 0; i < MAX_DEVICES; i++) {
        const struct device *d = &s->dev[i];
        if (!d->used || d->gone) continue;
        int len = snprintf(seen + n, sizeof(seen) - n, " %s %04x:%04x (%s)", d->info.slot, d->info.vid,
                           d->info.pid, d->info.product);
        if (len < 0 || (size_t)len >= sizeof(seen) - n) break;
        n += (size_t)len;
    }
    for (const char *p = seen; *p; p++)
        sig = (sig ^ (uint8_t)*p) * 16777619u;
    if (sig == s->radio_log_sig) return;
    s->radio_log_sig = sig;
    logmsg("the PS5's own Bluetooth radio was not identified, so nothing is offered; devices seen:%s",
           seen[0] ? seen : " none");
}

void devices_scan(struct server *s)
{
    uint64_t now = now_ms();
    struct ub_node nodes[MAX_DEVICES];
    /* A claim or release holds the system's USB locks for seconds, and reading any device would wait behind
     * it, with every import stalled meanwhile: look again when it is done. */
    for (unsigned i = 0; i < MAX_DEVICES; i++)
        if (s->dev[i].used && s->dev[i].running != TASK_NONE) {
            s->next_scan = now + BUSY_RESCAN_MS;
            return;
        }
    int n = s->be->ops->list(s->be, nodes, MAX_DEVICES);
    s->last_scan = now;
    bool active = s->session_active || now - s->last_status < 2 * SCAN_IDLE_MS;
    s->next_scan = now + (active ? SCAN_ACTIVE_MS : SCAN_IDLE_MS);
    s->dirty = true;
    if (n < 0) return;
    for (unsigned i = 0; i < MAX_DEVICES; i++)
        s->dev[i].seen = false;
    for (int k = 0; k < n; k++) {
        struct device *d = find_node(s, &nodes[k]);
        if (d && (claimed(d) || d->running != TASK_NONE)) {
            d->seen = true;
            if (!claimed(d) || d->running != TASK_NONE) continue;
            int rc = s->be->ops->present(d->handle);
            if (rc == -ENODEV) {
                devices_gone(s, d);
            } else if (rc == -EBUSY && d->state != EXP_RELEASING) {
                snprintf(d->error, sizeof(d->error), "a host driver attached to the claimed device");
                logmsg("%s: %s", d->info.slot, d->error);
                start_release(s, d);
            }
            continue;
        }
        struct usb_dev_info info;
        memset(&info, 0, sizeof(info));
        if (s->be->ops->probe(s->be, &nodes[k], &info)) {
            usb_info_free(&info);
            if (d) d->seen = true; /* busy elsewhere for a moment: keep what we knew */
            continue;
        }
        bool fresh = !d;
        add_or_update(s, d, &nodes[k], &info, now);
        d = find_node(s, &nodes[k]);
        if (fresh && d) note_radio(s, d);
    }
    for (unsigned i = 0; i < MAX_DEVICES; i++) {
        struct device *d = &s->dev[i];
        if (d->used && !d->gone && !d->seen) devices_gone(s, d);
    }
    report_missing_radio(s);
}

/* ---- convergence ----------------------------------------------------------------------------------------- */

static unsigned slots_used(const struct server *s)
{
    unsigned used = 0;
    for (unsigned i = 0; i < MAX_DEVICES; i++)
        used += s->dev[i].slots_held;
    return used;
}

static struct exp_inputs inputs(struct server *s, struct device *d, unsigned used, uint64_t now)
{
    struct excl_env env = { s->be->ops->claim_slots > used ? s->be->ops->claim_slots - used : 0,
                            s->be->ops->ps5_radio, s->radio_seen };
    d->match = rules_match(&s->rules, &d->info);
    d->verdict = exclude_check(&d->info, &env, d->match.allow_mounted);
    if (claimed(d)) d->verdict.block = EX_NONE;
    return (struct exp_inputs){
        .session_active = s->session_active && !s->quitting,
        .matched = d->match.enabled,
        .excluded = d->verdict.hard != EX_NONE,
        .blocked = d->verdict.block != EX_NONE,
        .settled = now - d->sig_since >= settle_ms(&d->info),
    };
}

void devices_converge(struct server *s)
{
    uint64_t now = now_ms();
    s->dirty = false;
    unsigned used = slots_used(s);
    for (unsigned i = 0; i < MAX_DEVICES; i++) {
        struct device *d = &s->dev[i];
        if (!d->used || d->gone) continue;
        struct exp_inputs in = inputs(s, d, used, now);
        enum exp_action act = export_step(d->state, &in);
        if (act == ACT_CLAIM && d->running == TASK_NONE) {
            used += d->info.nifaces;
            start_claim(s, d);
        } else if (act == ACT_RELEASE) {
            start_release(s, d);
        } else if (d->state == EXP_CLAIMING && !(in.session_active && in.matched)) {
            d->release_wanted = true;
        } else if (d->state == EXP_VISIBLE && in.session_active && in.matched && !in.excluded && !in.settled &&
                   d->sig_since + settle_ms(&d->info) < s->next_scan) {
            s->next_scan = d->sig_since + settle_ms(&d->info);
        }
    }
}

static void clear_errors(struct server *s)
{
    for (unsigned i = 0; i < MAX_DEVICES; i++) {
        struct device *d = &s->dev[i];
        if (!d->used) continue;
        d->error[0] = 0;
        d->claim_tries = 0;
        if (d->state == EXP_ERROR) d->state = EXP_VISIBLE;
    }
}

void devices_apply_rules(struct server *s, const struct rule_set *set, bool session_active)
{
    s->rules = *set;
    s->session_active = session_active;
    clear_errors(s);
    devices_scan(s);
    devices_converge(s);
}

void devices_rescan(struct server *s)
{
    s->be->ops->rescan(s->be);
    clear_errors(s);
    devices_scan(s);
    devices_converge(s);
}

/* ---- transfers ------------------------------------------------------------------------------------------- */

void devices_io(struct server *s, struct device *d, short revents)
{
    if (!d->eng || d->state == EXP_RELEASING) return;
    int rc = engine_reap(d->eng);
    /* A revoked node stays ready for ever; treat it as the unplug it is. */
    if (rc == -ENODEV || (revents & (POLLERR | POLLHUP | POLLNVAL))) devices_gone(s, d);
}

void devices_importer_gone(struct device *d)
{
    d->importer = NULL;
    if (d->state == EXP_IMPORTED) d->state = EXP_EXPORTED;
    if (d->eng) engine_client_gone(d->eng);
}

bool devices_idle(const struct server *s)
{
    for (unsigned i = 0; i < MAX_DEVICES; i++)
        if (s->dev[i].handle || s->dev[i].running != TASK_NONE) return false;
    return true;
}

/* ---- status ---------------------------------------------------------------------------------------------- */

static const char *speed_name(uint8_t speed)
{
    switch (speed) {
    case USBIP_SPEED_LOW: return "low";
    case USBIP_SPEED_FULL: return "full";
    case USBIP_SPEED_SUPER: return "super";
    default: return "high";
    }
}

static void member(struct sbuf *o, const char *key, const char *value)
{
    sb_printf(o, "\"%s\":", key);
    sb_json_string(o, value);
}

static void reason_object(struct sbuf *o, const char *key, const char *id, const char *reason)
{
    sb_printf(o, ",\"%s\":{", key);
    member(o, "id", id);
    sb_puts(o, ",");
    member(o, "reason", reason);
    sb_puts(o, "}");
}

static void device_status(struct sbuf *o, const struct device *d, const struct exp_inputs *in)
{
    const struct usb_dev_info *i = &d->info;
    char key[256];
    snprintf(key, sizeof(key), "%s:%04x:%04x:%s:%u", i->slot, i->vid, i->pid, i->serial, i->plugtime);
    sb_puts(o, "{");
    member(o, "key", key);
    sb_printf(o, ",\"bus\":%u,", i->bus);
    member(o, "slot", i->slot);
    sb_printf(o, ",\"vid\":\"%04x\",\"pid\":\"%04x\",", i->vid, i->pid);
    member(o, "vendor", i->vendor);
    sb_puts(o, ",");
    member(o, "product", i->product);
    if (i->serial[0]) {
        sb_puts(o, ",");
        member(o, "serial", i->serial);
    }
    sb_printf(o, ",\"class\":%u,\"speed\":\"%s\",\"interfaces\":[", i->cls, speed_name(i->speed));
    for (unsigned k = 0; k < i->nifaces; k++) {
        sb_printf(o, "%s{\"n\":%u,\"class\":%u,", k ? "," : "", i->iface[k].number, i->iface[k].cls);
        member(o, "driver", i->iface[k].driver);
        sb_puts(o, "}");
    }
    sb_printf(o, "],\"state\":\"%s\"", export_status(d->state, in));
    if (d->verdict.hard != EX_NONE)
        reason_object(o, "excluded", excl_name(d->verdict.hard), excl_reason(d->verdict.hard));
    else
        sb_puts(o, ",\"excluded\":null");
    if (d->state == EXP_ERROR)
        reason_object(o, "blocked", "claim-failed", d->error);
    else if (d->verdict.hard == EX_NONE && d->verdict.block != EX_NONE)
        reason_object(o, "blocked", excl_name(d->verdict.block), excl_reason(d->verdict.block));
    else
        sb_puts(o, ",\"blocked\":null");
    sb_puts(o, ",\"matched_rules\":[");
    bool first = true;
    for (unsigned k = 0; k < USBIPD_MAX_RULES; k++) {
        if (!(d->match.mask & (1u << k))) continue;
        sb_printf(o, "%s%u", first ? "" : ",", k);
        first = false;
    }
    sb_printf(o, "],\"offer\":{\"model\":{\"vid\":\"%04x\",\"pid\":\"%04x\"},\"exact\":", i->vid, i->pid);
    if (i->serial[0]) {
        sb_printf(o, "{\"vid\":\"%04x\",\"pid\":\"%04x\",", i->vid, i->pid);
        member(o, "serial", i->serial);
        sb_puts(o, "}");
    } else {
        sb_puts(o, "null");
    }
    sb_puts(o, ",\"slot\":{");
    member(o, "slot", i->slot);
    sb_puts(o, "}}}");
}

void devices_status(struct server *s, struct sbuf *o)
{
    uint64_t now = now_ms();
    s->last_status = now;
    if (now - s->last_scan >= SCAN_ACTIVE_MS / 2) {
        devices_scan(s);
        devices_converge(s);
    }
    unsigned used = slots_used(s);
    sb_printf(o, "\"mode\":\"%s\",\"slots\":{\"used\":%u,\"total\":%u},\"devices\":[",
              s->session_active ? "serve" : "list", used, s->be->ops->claim_slots);
    bool first = true;
    for (unsigned k = 0; k < MAX_DEVICES; k++) {
        struct device *d = &s->dev[k];
        if (!d->used || d->gone) continue;
        struct exp_inputs in = inputs(s, d, used, now);
        if (!first) sb_puts(o, ",");
        first = false;
        device_status(o, d, &in);
    }
    sb_puts(o, "],\"exclusions\":[");
    for (int id = EX_NONE + 1; id < EXCL_COUNT; id++) {
        sb_puts(o, id > EX_NONE + 1 ? ",{" : "{");
        member(o, "id", excl_name((enum excl_id)id));
        sb_puts(o, ",");
        member(o, "reason", excl_reason((enum excl_id)id));
        sb_puts(o, "}");
    }
    sb_puts(o, "]");
}
