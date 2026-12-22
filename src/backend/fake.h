/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Invented devices for Linux hosts: the manager's tests, the guest and core glue, and this repository's own tests
 * run against it. The bus is described by an optional JSON file that is re-read whenever it changes, so plugging
 * and unplugging is rewriting the file (rename a new one over it):
 *
 *   {"buses":{"0":"104d:9108"},                       optional controller PCI ids; bus 0 defaults to the
 *                                                     PS5's internal controller, others to an APU controller
 *    "devices":[{"slot":"1-3","vid":"046d","pid":"c31c",                                   required
 *                "kind":"keyboard"|"storage"|"test"|"generic",                              default generic
 *                "vendor","product","serial","bcd":"0100","speed":"low"|"full"|"high"|"super",
 *                "class","subclass","protocol",
 *                "interfaces":[{"class","subclass","protocol","driver":"usb_hid0"}],
 *                "mounted","uplink","noperm","claim_fail","reattach": bool}]}
 *
 * Without a file there is a keyboard (1-1), a 4 MiB mass-storage disk (1-2), a test device (2-3.1) behind a hub
 * (2-3), a DualSense (1-4) and an internal Bluetooth radio (0-1).
 *
 * keyboard  a boot-protocol keyboard that presses and releases Left Shift every 500 ms.
 * storage   Bulk-Only mass storage; block n holds byte (n * 31 + offset) & 0xff until written.
 * test      vendor class. Interface 0: bulk OUT 0x02 looped back on bulk IN 0x81, interrupt IN 0x83 that never
 *           completes. Interface 1 alternate 1: isochronous IN 0x84 (packet i carries 100 + 50 * (i % 3) bytes,
 *           byte j = (i + j) & 0xff) and OUT 0x05. Vendor requests (bmRequestType 0x40/0xc0): 1 stores and returns
 *           data, 2 stalls, 3 returns the setup packet, 4 answers after 300 ms, 5 halts endpoint wValue.
 */
#ifndef USBIPD_FAKE_H
#define USBIPD_FAKE_H

#include "backend.h"

/* path may be NULL. */
struct backend *fake_backend_new(const char *path);
void fake_backend_free(struct backend *be);

#endif
