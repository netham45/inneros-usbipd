/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The controller connection; the protocol is described in proto/control.h. */
#include "control.h"
#include "server.h"
#include "util.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

void control_accept(struct server *s)
{
    for (;;) {
        int fd = accept(s->control.listener, NULL, NULL);
        if (fd < 0) return;
        if (s->control.had_controller || set_nonblocking(fd) || !(s->control.in = malloc(USBIPD_CONTROL_LINE))) {
            close(fd);
            continue;
        }
#ifdef SO_NOSIGPIPE
        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
        s->control.fd = fd;
        s->control.in_len = 0;
        s->control.had_controller = true;
    }
}

static void begin_reply(struct sbuf *o, const struct json *id, bool ok)
{
    sb_puts(o, "{\"id\":");
    if (id && id->type == JSON_NUM)
        sb_puts(o, id->str);
    else if (id && id->type == JSON_STR)
        sb_json_string(o, id->str);
    else
        sb_puts(o, "null");
    sb_puts(o, ok ? ",\"ok\":true" : ",\"ok\":false");
}

static void error_reply(struct sbuf *o, const struct json *id, const char *code, const char *message)
{
    begin_reply(o, id, false);
    sb_puts(o, ",\"error\":{\"code\":");
    sb_json_string(o, code);
    sb_puts(o, ",\"message\":");
    sb_json_string(o, message);
    sb_puts(o, "}}\n");
}

static void request(struct server *s, const char *line, size_t len)
{
    struct sbuf *o = &s->control.out;
    struct json *req = json_parse(line, len);
    const struct json *id = json_get(req, "id");
    const char *op = json_string(json_get(req, "op"));
    if (!req || !op || !id || (id->type != JSON_NUM && id->type != JSON_STR)) {
        error_reply(o, id, "bad_request", "a request is an object with \"id\" and \"op\"");
    } else if (!strcmp(op, "hello")) {
        long proto = 0;
        if (!json_int(json_get(req, "proto"), &proto) || proto != USBIPD_CONTROL_PROTO) {
            error_reply(o, id, "bad_proto", "only protocol 1 is spoken here");
        } else {
            begin_reply(o, id, true);
            sb_printf(o, ",\"proto\":%d,\"version\":\"%s\"}\n", USBIPD_CONTROL_PROTO, USBIPD_VERSION);
        }
    } else if (!strcmp(op, "status")) {
        begin_reply(o, id, true);
        sb_puts(o, ",");
        devices_status(s, o);
        sb_puts(o, "}\n");
    } else if (!strcmp(op, "rules")) {
        static struct rule_set set; /* too large for the stack of every caller; one controller only */
        char why[128];
        bool session;
        if (!json_bool(json_get(req, "session_active"), &session)) {
            error_reply(o, id, "bad_rules", "session_active must be a boolean");
        } else if (rules_parse(json_get(req, "rules"), &set, why, sizeof(why))) {
            error_reply(o, id, "bad_rules", why);
        } else {
            devices_apply_rules(s, &set, session);
            begin_reply(o, id, true);
            sb_puts(o, "}\n");
        }
    } else if (!strcmp(op, "rescan")) {
        devices_rescan(s);
        begin_reply(o, id, true);
        sb_puts(o, "}\n");
    } else if (!strcmp(op, "quit")) {
        begin_reply(o, id, true);
        sb_puts(o, "}\n");
        server_quit(s);
    } else {
        error_reply(o, id, "unknown_op", "no such operation");
    }
    json_free(req);
}

void control_close(struct server *s)
{
    if (s->control.fd >= 0) close(s->control.fd);
    s->control.fd = -1;
    free(s->control.in);
    s->control.in = NULL;
    sb_free(&s->control.out);
    s->control.out_off = 0;
}

void control_flush(struct server *s)
{
    struct control *c = &s->control;
    while (c->fd >= 0 && c->out_off < c->out.len) {
        ssize_t n = send(c->fd, c->out.p + c->out_off, c->out.len - c->out_off, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK) {
                control_close(s);
                server_quit(s);
            }
            return;
        }
        c->out_off += (size_t)n;
    }
    if (c->out_off == c->out.len) c->out.len = c->out_off = 0;
}

void control_io(struct server *s, short revents)
{
    struct control *c = &s->control;
    if (c->fd < 0 || !(revents & (POLLIN | POLLHUP | POLLERR))) return;
    ssize_t n = recv(c->fd, c->in + c->in_len, USBIPD_CONTROL_LINE - c->in_len, 0);
    if (n < 0 && (errno == EAGAIN || errno == EINTR || errno == EWOULDBLOCK)) return;
    if (n <= 0) {
        /* The controller is gone: give everything back and leave. */
        control_close(s);
        server_quit(s);
        return;
    }
    c->in_len += (size_t)n;
    char *start = c->in, *end = c->in + c->in_len, *nl;
    while (c->fd >= 0 && (nl = memchr(start, '\n', (size_t)(end - start)))) {
        if (nl > start) request(s, start, (size_t)(nl - start));
        start = nl + 1;
    }
    if (c->fd < 0) return;
    c->in_len = (size_t)(end - start);
    memmove(c->in, start, c->in_len);
    if (c->in_len == USBIPD_CONTROL_LINE) {
        logmsg("control line too long");
        control_close(s);
        server_quit(s);
    }
}
