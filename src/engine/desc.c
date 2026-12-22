/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "usbdev.h"

#include <stdlib.h>
#include <string.h>

enum { DT_CONFIG = 2, DT_INTERFACE = 4, DT_ENDPOINT = 5, DT_SS_EP_COMP = 0x30 };

static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }

int usb_config_parse(const uint8_t *d, size_t len, struct usb_config *out)
{
    memset(out, 0, sizeof(*out));
    if (len < 9 || d[0] < 9 || d[1] != DT_CONFIG) return -1;
    size_t total = le16(d + 2);
    if (total < len) len = total;
    out->value = d[5];
    struct usb_alt *alt = NULL;
    struct usb_ep_desc *ep = NULL;
    int last_number = -1;
    for (size_t off = d[0]; off + 2 <= len; off += d[off]) {
        const uint8_t *p = d + off;
        if (p[0] < 2 || off + p[0] > len) return -1;
        if (p[1] == DT_INTERFACE && p[0] >= 9) {
            /* The host numbers interfaces in the order their descriptors appear (FreeBSD usb_config_parse). */
            if (p[2] != last_number) {
                last_number = p[2];
                if (out->nifaces == USB_MAX_IFACES) return -1;
                out->nifaces++;
            }
            if (out->nalts == USB_MAX_ALTS) return -1;
            alt = &out->alt[out->nalts++];
            *alt = (struct usb_alt){ (uint8_t)(out->nifaces - 1), p[2], p[3], p[5], p[6], p[7],
                                     (uint16_t)out->neps, 0 };
            ep = NULL;
        } else if (p[1] == DT_ENDPOINT && p[0] >= 7 && alt) {
            if (out->neps == USB_MAX_EPS || !(p[2] & 0x0f)) return -1;
            ep = &out->ep[out->neps++];
            ep->addr = p[2] & 0x8f;
            ep->attr = p[3];
            ep->mps = le16(p + 4);
            ep->interval = p[6];
            /* High-bandwidth high-speed endpoints move up to three transactions per microframe. */
            ep->max_packet = (uint32_t)(ep->mps & 0x7ff) * (1 + ((ep->mps >> 11) & 3));
            alt->num_eps++;
        } else if (p[1] == DT_SS_EP_COMP && p[0] >= 6 && ep && (ep->attr & 3) == 1) {
            uint32_t bytes = le16(p + 4);
            if (bytes) ep->max_packet = bytes;
        }
    }
    return 0;
}

int usb_config_iface_index(const struct usb_config *cfg, uint8_t number)
{
    for (unsigned i = 0; i < cfg->nalts; i++)
        if (cfg->alt[i].number == number) return cfg->alt[i].iface_index;
    return -1;
}

const struct usb_alt *usb_config_alt(const struct usb_config *cfg, unsigned iface_index, uint8_t alt)
{
    for (unsigned i = 0; i < cfg->nalts; i++)
        if (cfg->alt[i].iface_index == iface_index && cfg->alt[i].alt == alt) return &cfg->alt[i];
    return NULL;
}

const struct usb_ep_desc *usb_config_ep(const struct usb_config *cfg, const uint8_t alt[USB_MAX_IFACES],
                                        uint8_t addr)
{
    for (unsigned i = 0; i < cfg->nalts; i++) {
        const struct usb_alt *a = &cfg->alt[i];
        if (alt[a->iface_index] != a->alt) continue;
        for (unsigned e = a->first_ep; e < (unsigned)a->first_ep + a->num_eps; e++)
            if (cfg->ep[e].addr == addr) return &cfg->ep[e];
    }
    return NULL;
}

int usb_info_set_config(struct usb_dev_info *info, const uint8_t *d, size_t len)
{
    struct usb_config *cfg = malloc(sizeof(*cfg));
    uint8_t *copy = malloc(len ? len : 1);
    if (!cfg || !copy || usb_config_parse(d, len, cfg)) {
        free(cfg);
        free(copy);
        return -1;
    }
    memcpy(copy, d, len);
    free(info->config);
    info->config = copy;
    info->config_len = (uint32_t)len;
    info->config_value = cfg->value;
    info->nifaces = cfg->nifaces;
    memset(info->iface, 0, sizeof(info->iface));
    for (unsigned i = 0; i < cfg->nifaces; i++) {
        const struct usb_alt *a = usb_config_alt(cfg, i, 0);
        for (unsigned k = 0; !a && k < cfg->nalts; k++)
            if (cfg->alt[k].iface_index == i) a = &cfg->alt[k];
        info->iface[i].number = a->number;
        info->iface[i].cls = a->cls;
        info->iface[i].subcls = a->subcls;
        info->iface[i].proto = a->proto;
    }
    free(cfg);
    return 0;
}

void usb_info_free(struct usb_dev_info *info)
{
    free(info->config);
    info->config = NULL;
    info->config_len = 0;
}
