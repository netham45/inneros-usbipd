/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Stock FreeBSD: DETACH takes a device, and going through the unconfigured state gives it back. There is no
 * per-process claim table, so a daemon that is killed leaves its devices without a driver until they are
 * replugged or reconfigured. */
#include "freebsd.h"
#include "ugen.h"

struct backend *freebsd_backend_new(void)
{
    static const struct ugen_flavor flavor = { .name = "freebsd" };
    return ugen_backend_new(&flavor);
}
