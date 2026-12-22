/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The main loop. Everything waits in poll(); there is no timer tick and no spinning. */
#include "server.h"
#include "util.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define WORKERS 4
#define QUIT_MS 8000 /* the longest a give-back may take before the process leaves anyway */

int set_nonblocking(int fd)
{
    int flags = fcntl(fd, F_GETFL, 0);
    return flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) ? -1 : 0;
}

int listen_loopback(uint16_t port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port) };
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(fd, (struct sockaddr *)&a, sizeof(a)) || listen(fd, 8) || set_nonblocking(fd)) {
        logmsg("cannot listen on 127.0.0.1:%u: %s", port, strerror(errno));
        close(fd);
        return -1;
    }
    return fd;
}

static int signal_pipe[2];

static void on_signal(int sig)
{
    (void)sig;
    int saved = errno;
    ssize_t n = write(signal_pipe[1], "", 1);
    (void)n;
    errno = saved;
}

void server_quit(struct server *s)
{
    if (s->quitting) return;
    s->quitting = true;
    s->session_active = false;
    s->dirty = true;
    s->quit_deadline = now_ms() + QUIT_MS;
}

static void sooner(uint64_t *deadline, uint64_t t)
{
    if (t && (!*deadline || t < *deadline)) *deadline = t;
}

/* Whether the loop has completions to wait for. Once a release starts the handle belongs to its worker. */
static bool transferring(const struct device *d)
{
    return d->eng && d->state != EXP_RELEASING && engine_has_active(d->eng);
}

static void serve(struct server *s)
{
    struct pollfd p[5 + MAX_CONNS + MAX_DEVICES];
    int conn_at[MAX_CONNS], dev_at[MAX_DEVICES];
    for (;;) {
        uint64_t now = now_ms(), deadline = 0;
        nfds_t n = 0;
        p[n++] = (struct pollfd){ signal_pipe[0], POLLIN, 0 };
        p[n++] = (struct pollfd){ workers_fd(s->workers), POLLIN, 0 };
        p[n++] = (struct pollfd){ s->usbip_listener, POLLIN, 0 };
        p[n++] = (struct pollfd){ s->control.listener, POLLIN, 0 };
        p[n++] = (struct pollfd){ s->control.fd,
                                  (short)(POLLIN | (s->control.out_off < s->control.out.len ? POLLOUT : 0)), 0 };
        for (unsigned i = 0; i < MAX_CONNS; i++) {
            conn_at[i] = -1;
            if (!s->conns[i]) continue;
            conn_at[i] = (int)n;
            sooner(&deadline, conn_prepare(s->conns[i], &p[n++]));
        }
        for (unsigned i = 0; i < MAX_DEVICES; i++) {
            struct device *d = &s->dev[i];
            dev_at[i] = -1;
            if (!transferring(d)) continue;
            int fd = s->be->ops->fd(d->handle);
            if (fd >= 0) {
                dev_at[i] = (int)n;
                p[n++] = (struct pollfd){ fd, POLLIN, 0 };
            }
            int ms = s->be->ops->next_timeout(d->handle);
            if (ms >= 0) sooner(&deadline, now + (uint64_t)ms + (ms ? 0 : 1));
        }
        sooner(&deadline, s->next_scan ? s->next_scan : now);
        if (s->quitting) sooner(&deadline, s->quit_deadline);
        if (!s->control.had_controller) sooner(&deadline, s->control_deadline);
        if (s->dirty) deadline = now;

        int timeout = !deadline ? -1 : deadline <= now ? 0 : (int)(deadline - now);
        if (poll(p, n, timeout) < 0 && errno != EINTR) {
            logmsg("poll: %s", strerror(errno));
            server_quit(s);
        }
        now = now_ms();

        if (p[0].revents) {
            char buf[16];
            while (read(signal_pipe[0], buf, sizeof(buf)) > 0)
                ;
            server_quit(s);
        }
        if (p[1].revents) workers_drain(s->workers);
        if (p[2].revents) conns_accept(s);
        if (p[3].revents) control_accept(s);
        else if (p[4].fd >= 0) control_io(s, p[4].revents);
        for (unsigned i = 0; i < MAX_CONNS; i++)
            if (s->conns[i]) conn_io(s, s->conns[i], conn_at[i] >= 0 ? p[conn_at[i]].revents : 0, now);
        for (unsigned i = 0; i < MAX_DEVICES; i++) {
            struct device *d = &s->dev[i];
            if (!transferring(d)) continue;
            short rev = dev_at[i] >= 0 ? p[dev_at[i]].revents : 0;
            if (rev || s->be->ops->fd(d->handle) < 0) devices_io(s, d, rev);
        }
        if (!s->control.had_controller && s->control_deadline && now >= s->control_deadline) {
            logmsg("no controller; leaving");
            s->control_deadline = 0;
            server_quit(s);
        }
        if (now >= s->next_scan) devices_scan(s);
        if (s->dirty) devices_converge(s);
        for (unsigned i = 0; i < MAX_CONNS; i++)
            if (s->conns[i]) conn_flush(s, s->conns[i]);
        control_flush(s);
        if (s->quitting && (now >= s->quit_deadline || (!s->dirty && devices_idle(s)))) return;
    }
}

int server_run(struct backend *be, const struct server_config *cfg)
{
    struct server *s = calloc(1, sizeof(*s));
    if (!s) return 1;
    s->cfg = *cfg;
    s->be = be;
    s->control.fd = -1;
    s->control.listener = listen_loopback(cfg->control_port);
    s->usbip_listener = listen_loopback(cfg->usbip_port);
    if (s->control.listener < 0 || s->usbip_listener < 0 || pipe(signal_pipe) || set_nonblocking(signal_pipe[0]) ||
        set_nonblocking(signal_pipe[1]) || !(s->workers = workers_start(WORKERS))) {
        free(s);
        return 1;
    }
    struct sigaction sa = { .sa_handler = on_signal };
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
    if (cfg->control_wait_ms) s->control_deadline = now_ms() + cfg->control_wait_ms;
    if (cfg->export_all) {
        s->session_active = true;
        s->rules.n = 1;
        s->rules.r[0] = (struct rule){ .name = "all", .enabled = true, .kind = RULE_ALL };
    }
    logmsg("%s backend, USB/IP on 127.0.0.1:%u, control on 127.0.0.1:%u", be->ops->name, cfg->usbip_port,
           cfg->control_port);
    serve(s);
    control_flush(s);
    conns_close_all(s);
    control_close(s);
    close(s->control.listener);
    close(s->usbip_listener);
    /* A call still stuck in the kernel dies with the process, which also drops its claims. */
    if (devices_idle(s)) {
        workers_stop(s->workers);
        for (unsigned i = 0; i < MAX_DEVICES; i++)
            usb_info_free(&s->dev[i].info);
        free(s);
    } else {
        logmsg("leaving with a device still busy");
    }
    close(signal_pipe[0]);
    close(signal_pipe[1]);
    return 0;
}
