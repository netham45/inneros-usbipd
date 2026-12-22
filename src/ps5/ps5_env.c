/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "ps5_env.h"

#include <ps5/kernel.h>
#include <stdio.h>
#include <unistd.h>

bool ps5_has_cap62(void)
{
    uint8_t caps[16];
    return !kernel_get_ucred_caps(getpid(), caps) && (caps[7] & 0x40);
}

int ps5_set_cap62(void)
{
    uint8_t caps[16];
    if (kernel_get_ucred_caps(getpid(), caps)) return -1;
    caps[7] |= 0x40;
    return kernel_set_ucred_caps(getpid(), caps) ? -1 : 0;
}

uint32_t ps5_firmware(void) { return kernel_get_fw_version(); }

int sceKernelSendNotificationRequest(int, void *, size_t, int);

void ps5_notify(const char *text)
{
    /* Request shape from Payload Manager v0.5.2 include/notification.h. */
    struct {
        char header[45], message[3075];
    } n = { 0 };
    snprintf(n.message, sizeof(n.message), "%s", text);
    sceKernelSendNotificationRequest(0, &n, sizeof(n), 0);
}
