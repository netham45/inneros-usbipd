/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef USBIPD_PS5_ENV_H
#define USBIPD_PS5_ENV_H

#include <stdbool.h>
#include <stdint.h>

/* sceCaps[0] bit 62 of this process's credentials: the kernel hides UQ_LIBUSBD_NO_PERM devices' plug time
 * from processes without it (0xba4db2), the same bit the manager sets for its own census. */
bool ps5_has_cap62(void);
/* 0, or -1 when the credentials could not be changed. */
int ps5_set_cap62(void);
uint32_t ps5_firmware(void);
/* A toast on the TV. */
void ps5_notify(const char *text);

#endif
