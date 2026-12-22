/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "usbip.h"

#include <string.h>

void usbip_put_op(uint8_t p[USBIP_OP_LEN], uint16_t code, uint32_t status)
{
    be16_put(p, USBIP_VERSION);
    be16_put(p + 2, code);
    be32_put(p + 4, status);
}

void usbip_get_cmd(const uint8_t p[USBIP_HDR_LEN], struct usbip_cmd *cmd)
{
    cmd->command = be32_get(p);
    cmd->seqnum = be32_get(p + 4);
    cmd->devid = be32_get(p + 8);
    cmd->direction = be32_get(p + 12);
    cmd->ep = be32_get(p + 16);
    cmd->transfer_flags = be32_get(p + 20);
    cmd->unlink_seqnum = cmd->transfer_flags;
    cmd->transfer_buffer_length = be32_get(p + 24);
    cmd->start_frame = be32_get(p + 28);
    cmd->number_of_packets = be32_get(p + 32);
    cmd->interval = be32_get(p + 36);
    memcpy(cmd->setup, p + 40, 8);
}

/* A server leaves devid, direction and ep zero in replies. */
static void put_ret_basic(uint8_t p[USBIP_HDR_LEN], uint32_t command, uint32_t seqnum)
{
    memset(p, 0, USBIP_HDR_LEN);
    be32_put(p, command);
    be32_put(p + 4, seqnum);
}

void usbip_put_ret_submit(uint8_t p[USBIP_HDR_LEN], uint32_t seqnum, int32_t status, uint32_t actual_length,
                          uint32_t number_of_packets, uint32_t error_count)
{
    put_ret_basic(p, USBIP_RET_SUBMIT, seqnum);
    be32_put(p + 20, (uint32_t)status);
    be32_put(p + 24, actual_length);
    be32_put(p + 32, number_of_packets);
    be32_put(p + 36, error_count);
}

void usbip_put_ret_unlink(uint8_t p[USBIP_HDR_LEN], uint32_t seqnum, int32_t status)
{
    put_ret_basic(p, USBIP_RET_UNLINK, seqnum);
    be32_put(p + 20, (uint32_t)status);
}

static void put_field(uint8_t *p, size_t size, const char *s)
{
    size_t n = strnlen(s, size - 1);
    memcpy(p, s, n);
    memset(p + n, 0, size - n);
}

void usbip_put_devrec(uint8_t p[USBIP_DEV_LEN], const struct usbip_devrec *dev)
{
    put_field(p, USBIP_PATH_LEN, dev->path);
    put_field(p + 256, USBIP_BUSID_LEN, dev->busid);
    be32_put(p + 288, dev->busnum);
    be32_put(p + 292, dev->devnum);
    be32_put(p + 296, dev->speed);
    be16_put(p + 300, dev->vid);
    be16_put(p + 302, dev->pid);
    be16_put(p + 304, dev->bcd);
    p[306] = dev->cls;
    p[307] = dev->subcls;
    p[308] = dev->proto;
    p[309] = dev->config_value;
    p[310] = dev->num_configs;
    p[311] = dev->num_ifaces;
}

void usbip_get_iso(const uint8_t p[USBIP_ISO_LEN], struct usbip_iso *iso)
{
    iso->offset = be32_get(p);
    iso->length = be32_get(p + 4);
    iso->actual_length = be32_get(p + 8);
    iso->status = (int32_t)be32_get(p + 12);
}

void usbip_put_iso(uint8_t p[USBIP_ISO_LEN], const struct usbip_iso *iso)
{
    be32_put(p, iso->offset);
    be32_put(p + 4, iso->length);
    be32_put(p + 8, iso->actual_length);
    be32_put(p + 12, (uint32_t)iso->status);
}
