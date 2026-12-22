/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "server.h"
#include "util.h"

#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <unistd.h>

#define MAX_THREADS 8

struct workers {
    pthread_mutex_t lock;
    pthread_cond_t cond;
    struct task *head, *tail; /* waiting */
    struct task *done_head, *done_tail;
    bool stop;
    int pipe[2];
    unsigned n;
    pthread_t threads[MAX_THREADS];
};

static void append(struct task **head, struct task **tail, struct task *t)
{
    t->next = NULL;
    if (*tail)
        (*tail)->next = t;
    else
        *head = t;
    *tail = t;
}

static void *worker(void *arg)
{
    struct workers *w = arg;
    pthread_mutex_lock(&w->lock);
    for (;;) {
        while (!w->head && !w->stop)
            pthread_cond_wait(&w->cond, &w->lock);
        struct task *t = w->head;
        if (!t) break;
        w->head = t->next;
        if (!w->head) w->tail = NULL;
        pthread_mutex_unlock(&w->lock);
        t->run(t);
        pthread_mutex_lock(&w->lock);
        append(&w->done_head, &w->done_tail, t);
        /* The pipe is non-blocking: when it is full a wake-up is already pending. */
        ssize_t n = write(w->pipe[1], "", 1);
        (void)n;
    }
    pthread_mutex_unlock(&w->lock);
    return NULL;
}

struct workers *workers_start(unsigned n)
{
    struct workers *w = calloc(1, sizeof(*w));
    if (!w) return NULL;
    pthread_mutex_init(&w->lock, NULL);
    pthread_cond_init(&w->cond, NULL);
    if (pipe(w->pipe) || set_nonblocking(w->pipe[0]) || set_nonblocking(w->pipe[1])) {
        free(w);
        return NULL;
    }
    for (; w->n < n && w->n < MAX_THREADS; w->n++)
        if (pthread_create(&w->threads[w->n], NULL, worker, w)) break;
    if (!w->n) {
        free(w);
        return NULL;
    }
    return w;
}

void workers_submit(struct workers *w, struct task *t)
{
    pthread_mutex_lock(&w->lock);
    append(&w->head, &w->tail, t);
    pthread_cond_signal(&w->cond);
    pthread_mutex_unlock(&w->lock);
}

int workers_fd(const struct workers *w) { return w->pipe[0]; }

void workers_drain(struct workers *w)
{
    char buf[64];
    while (read(w->pipe[0], buf, sizeof(buf)) > 0)
        ;
    pthread_mutex_lock(&w->lock);
    struct task *t = w->done_head;
    w->done_head = w->done_tail = NULL;
    pthread_mutex_unlock(&w->lock);
    while (t) {
        struct task *next = t->next;
        t->done(t);
        t = next;
    }
}

void workers_stop(struct workers *w)
{
    pthread_mutex_lock(&w->lock);
    w->stop = true;
    pthread_cond_broadcast(&w->cond);
    pthread_mutex_unlock(&w->lock);
    for (unsigned i = 0; i < w->n; i++)
        pthread_join(w->threads[i], NULL);
    close(w->pipe[0]);
    close(w->pipe[1]);
    pthread_mutex_destroy(&w->lock);
    pthread_cond_destroy(&w->cond);
    free(w);
}
