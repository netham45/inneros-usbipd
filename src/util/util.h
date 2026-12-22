/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef USBIPD_UTIL_H
#define USBIPD_UTIL_H

#include <stdint.h>
#include <stdio.h>
#include <time.h>

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

#define logmsg(...)                            \
    do {                                       \
        fprintf(stderr, "usbipd: " __VA_ARGS__); \
        fputc('\n', stderr);                   \
    } while (0)

static inline uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

#endif
