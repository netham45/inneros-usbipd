/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The PS5 calls usbipd-list makes, for building it on stock FreeBSD to check its output. */
#include "ps5_env.h"

bool ps5_has_cap62(void) { return false; }
int ps5_set_cap62(void) { return -1; }
uint32_t ps5_firmware(void) { return 0; }
void ps5_notify(const char *text) { (void)text; }
