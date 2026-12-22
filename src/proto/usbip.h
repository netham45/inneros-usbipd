/* SPDX-License-Identifier: GPL-3.0-or-later */
/* USB/IP wire format, protocol version 1.1.1 (Linux Documentation/usb/usbip_protocol.rst). All integers are
 * big-endian on the wire. */
#ifndef USBIPD_USBIP_H
#define USBIPD_USBIP_H

#include <stdint.h>

#define USBIP_VERSION 0x0111
#define OP_REQ_DEVLIST 0x8005
#define OP_REP_DEVLIST 0x0005
#define OP_REQ_IMPORT 0x8003
#define OP_REP_IMPORT 0x0003

#define USBIP_CMD_SUBMIT 0x0001
#define USBIP_CMD_UNLINK 0x0002
#define USBIP_RET_SUBMIT 0x0003
#define USBIP_RET_UNLINK 0x0004

#define USBIP_DIR_OUT 0
#define USBIP_DIR_IN 1

#define USBIP_OP_LEN 8
#define USBIP_HDR_LEN 48
#define USBIP_DEV_LEN 312
#define USBIP_IFACE_LEN 4
#define USBIP_BUSID_LEN 32
#define USBIP_PATH_LEN 256
#define USBIP_ISO_LEN 16
#define USBIP_NO_ISO 0xffffffffu

/* Linux enum usb_device_speed values used on the wire. */
#define USBIP_SPEED_LOW 1
#define USBIP_SPEED_FULL 2
#define USBIP_SPEED_HIGH 3
#define USBIP_SPEED_SUPER 5

/* Linux URB transfer_flags that change server behaviour. */
#define USBIP_URB_SHORT_NOT_OK 0x0001
#define USBIP_URB_ZERO_PACKET 0x0040

/* Linux errno values: the status field is a negated Linux errno whatever the server runs on. */
#define LX_EPIPE 32
#define LX_ENOENT 2
#define LX_ENOMEM 12
#define LX_EXDEV 18
#define LX_ENODEV 19
#define LX_EINVAL 22
#define LX_EPROTO 71
#define LX_EMSGSIZE 90
#define LX_ECONNRESET 104
#define LX_ETIMEDOUT 110
#define LX_EREMOTEIO 121

struct usbip_cmd {
    uint32_t command, seqnum, devid, direction, ep;
    /* CMD_SUBMIT */
    uint32_t transfer_flags, transfer_buffer_length, start_frame, number_of_packets, interval;
    uint8_t setup[8];
    /* CMD_UNLINK */
    uint32_t unlink_seqnum;
};

struct usbip_devrec {
    const char *path, *busid;
    uint32_t busnum, devnum, speed;
    uint16_t vid, pid, bcd;
    uint8_t cls, subcls, proto, config_value, num_configs, num_ifaces;
};

struct usbip_iso {
    uint32_t offset, length, actual_length;
    int32_t status;
};

static inline uint16_t be16_get(const uint8_t *p) { return (uint16_t)((p[0] << 8) | p[1]); }
static inline uint32_t be32_get(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
static inline void be16_put(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static inline void be32_put(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

void usbip_put_op(uint8_t p[USBIP_OP_LEN], uint16_t code, uint32_t status);
void usbip_get_cmd(const uint8_t p[USBIP_HDR_LEN], struct usbip_cmd *cmd);
void usbip_put_ret_submit(uint8_t p[USBIP_HDR_LEN], uint32_t seqnum, int32_t status, uint32_t actual_length,
                          uint32_t number_of_packets, uint32_t error_count);
void usbip_put_ret_unlink(uint8_t p[USBIP_HDR_LEN], uint32_t seqnum, int32_t status);
void usbip_put_devrec(uint8_t p[USBIP_DEV_LEN], const struct usbip_devrec *dev);
void usbip_get_iso(const uint8_t p[USBIP_ISO_LEN], struct usbip_iso *iso);
void usbip_put_iso(uint8_t p[USBIP_ISO_LEN], const struct usbip_iso *iso);

#endif
