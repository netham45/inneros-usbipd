/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Codec vectors, rule matching, exclusions, the export state machine and descriptor parsing. */
#include "exclude.h"
#include "fake.h"
#include "export.h"
#include "rules.h"
#include <errno.h>
#include "usbip.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;

#define CHECK(x)                                                \
    do {                                                        \
        if (!(x)) {                                             \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); \
            failures++;                                         \
        }                                                       \
    } while (0)

static void unhex(const char *s, uint8_t *out, size_t n)
{
    memset(out, 0, n);
    for (size_t i = 0; i < n; i++) {
        while (*s == ' ')
            s++;
        if (!*s) break;
        unsigned v;
        sscanf(s, "%2x", &v);
        out[i] = (uint8_t)v;
        s += 2;
    }
}

/* The HID capture at the end of usbip_protocol.rst. */
static void codec(void)
{
    uint8_t wire[48];
    struct usbip_cmd c;
    unhex("00000001 00000d05 0001000f 00000001 00000001 00000200 00000040 ffffffff 00000000 00000004 00000000 00000000",
          wire, sizeof(wire));
    usbip_get_cmd(wire, &c);
    CHECK(c.command == USBIP_CMD_SUBMIT && c.seqnum == 0xd05 && c.devid == 0x0001000f);
    CHECK(c.direction == USBIP_DIR_IN && c.ep == 1 && c.transfer_flags == 0x200);
    CHECK(c.transfer_buffer_length == 0x40 && c.start_frame == 0xffffffffu && c.number_of_packets == 0);
    CHECK(c.interval == 4);

    uint8_t expect[48], got[48];
    unhex("00000003 00000d06 00000000 00000000 00000000 00000000 00000040 ffffffff 00000000 00000000 00000000 00000000",
          expect, sizeof(expect));
    /* The capture's server put ffffffff at start_frame; this one sends 0 there. */
    be32_put(expect + 28, 0);
    usbip_put_ret_submit(got, 0xd06, 0, 0x40, 0, 0);
    CHECK(!memcmp(got, expect, 48));

    usbip_put_ret_unlink(got, 7, -LX_ECONNRESET);
    CHECK(be32_get(got) == USBIP_RET_UNLINK && be32_get(got + 4) == 7 && be32_get(got + 20) == 0xffffff98u);

    uint8_t op[8];
    usbip_put_op(op, OP_REP_IMPORT, 1);
    CHECK(!memcmp(op, "\x01\x11\x00\x03\x00\x00\x00\x01", 8));

    uint8_t dev[USBIP_DEV_LEN];
    struct usbip_devrec r = { "/sys/devices/usbipd/1-3.2", "1-3.2", 1, 7, 3, 0x046d, 0xc31c, 0x0110, 1, 2, 3, 1, 4, 5 };
    usbip_put_devrec(dev, &r);
    CHECK(!strcmp((char *)dev, r.path) && !strcmp((char *)dev + 256, "1-3.2") && be32_get(dev + 288) == 1);
    CHECK(be32_get(dev + 292) == 7 && be32_get(dev + 296) == 3 && be16_get(dev + 300) == 0x046d);
    CHECK(be16_get(dev + 302) == 0xc31c && be16_get(dev + 304) == 0x0110 && !memcmp(dev + 306, "\1\2\3\1\4\5", 6));

    struct usbip_iso iso = { 200, 192, 100, -LX_EXDEV }, back;
    uint8_t ib[USBIP_ISO_LEN];
    usbip_put_iso(ib, &iso);
    usbip_get_iso(ib, &back);
    CHECK(be32_get(ib) == 200 && be32_get(ib + 4) == 192 && back.actual_length == 100 && back.status == -18);
}

static struct usb_dev_info device(const char *slot, uint16_t vid, uint16_t pid, const char *serial, uint8_t cls,
                                  uint8_t index, const char *driver)
{
    /* Every device has bus address 1, as the first one behind an xhci controller does. */
    struct usb_dev_info d = { .vid = vid, .pid = pid, .index = index, .addr = 1 };
    snprintf(d.slot, sizeof(d.slot), "%s", slot);
    d.bus = (uint8_t)atoi(slot);
    snprintf(d.serial, sizeof(d.serial), "%s", serial);
    if (driver) {
        d.nifaces = 1;
        d.iface[0].cls = cls;
        snprintf(d.iface[0].driver, sizeof(d.iface[0].driver), "%s", driver);
    }
    return d;
}

static int parse(const char *text, struct rule_set *set)
{
    char err[128];
    struct json *j = json_parse(text, strlen(text));
    int rc = rules_parse(j, set, err, sizeof(err));
    json_free(j);
    return rc;
}

static void rules(void)
{
    static struct rule_set set;
    CHECK(!parse("[{\"name\":\"a\",\"enabled\":true,\"match\":{\"vid\":\"046D\",\"pid\":\"c52b\"}},"
                 "{\"name\":\"b\",\"enabled\":false,\"match\":{\"slot\":\"1-3.2\"},\"allow_mounted\":true},"
                 "{\"name\":\"c\",\"enabled\":true,\"match\":{\"vid\":\"046d\",\"pid\":\"c52b\",\"serial\":\"S1\"}}]",
                 &set));
    struct usb_dev_info d = device("1-3.2", 0x046d, 0xc52b, "S2", 0, 5, "usb_hid0");
    struct rule_match m = rules_match(&set, &d);
    /* A disabled rule matches for display but neither attaches nor confirms a mounted drive. */
    CHECK(m.mask == 3 && m.enabled && !m.allow_mounted);
    d = device("1-3", 0x046d, 0xc52b, "S1", 0, 5, "usb_hid0");
    m = rules_match(&set, &d);
    CHECK(m.mask == 5 && m.enabled);
    d = device("1-3.2", 1, 2, "", 0, 5, "usb_hid0");
    m = rules_match(&set, &d);
    CHECK(m.mask == 2 && !m.enabled);

    static const char *const bad[] = {
        "{}", "[1]", "[{\"name\":\"\",\"enabled\":true,\"match\":{\"slot\":\"1-1\"}}]",
        "[{\"name\":\"a\",\"match\":{\"slot\":\"1-1\"}}]", "[{\"name\":\"a\",\"enabled\":true,\"match\":{}}]",
        "[{\"name\":\"a\",\"enabled\":true,\"match\":{\"slot\":\"1-\"}}]",
        "[{\"name\":\"a\",\"enabled\":true,\"match\":{\"slot\":\"1-1.\"}}]",
        "[{\"name\":\"a\",\"enabled\":true,\"match\":{\"vid\":\"046d\"}}]",
        "[{\"name\":\"a\",\"enabled\":true,\"match\":{\"vid\":\"046d\",\"pid\":\"+1ff\"}}]",
        "[{\"name\":\"a\",\"enabled\":true,\"match\":{\"vid\":\"046d\",\"pid\":\"c52b\",\"serial\":\"\\u0001\"}}]",
        "[{\"name\":\"a\",\"enabled\":true,\"match\":{\"slot\":\"1-1\",\"port\":1}}]",
    };
    static struct rule_set untouched;
    untouched.n = 99;
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        CHECK(parse(bad[i], &untouched) == -1);
        CHECK(untouched.n == 99);
    }
}

/* On a PS5 whose own radio has been identified. */
static enum excl_id hard(struct usb_dev_info d)
{
    struct excl_env env = { 8, true, true };
    return exclude_check(&d, &env, false).hard;
}

static struct usb_dev_info bt(const char *slot, uint16_t vid, uint16_t pid)
{
    struct usb_dev_info d = device(slot, vid, pid, "", 0xe0, 2, "");
    d.cls = 0xe0;
    d.subcls = d.proto = 1;
    return d;
}

static void radio(void)
{
    struct usb_dev_info own = bt("0-1", 0x0e8d, 0x3603);
    CHECK(excl_identifies_radio(&own) && hard(own) == EX_INTERNAL_RADIO);
    /* A dongle of another make is the guest's to use, on the radio's bus too. */
    CHECK(hard(bt("1-2", 0x0a12, 0x0001)) == EX_NONE);
    CHECK(hard(bt("0-2", 0x0a12, 0x0001)) == EX_NONE);
    CHECK(hard(bt("0-1.2", 0x0a12, 0x0001)) == EX_NONE);
    /* The radio's model elsewhere cannot be told apart from it, and does not count as finding it. */
    struct usb_dev_info twin = bt("1-2", 0x0e8d, 0x3603);
    CHECK(hard(twin) == EX_INTERNAL_RADIO && !excl_identifies_radio(&twin));
    /* Nor can anything else on the radio's port. */
    CHECK(hard(bt("0-1", 0x0e8d, 0x3604)) == EX_INTERNAL_RADIO);
    /* Until the radio is identified nothing is offered; a system without one is not held to it. */
    struct usb_dev_info dongle = bt("1-2", 0x0a12, 0x0001);
    struct excl_env unidentified = { 8, true, false }, stock = { 8, false, false };
    CHECK(exclude_check(&dongle, &unidentified, false).hard == EX_NO_RADIO);
    CHECK(exclude_check(&dongle, &stock, false).hard == EX_NONE);
    CHECK(exclude_check(&twin, &stock, false).hard == EX_INTERNAL_RADIO);
}

/* The backend refuses by itself, whatever the caller decided. */
static void claim_refusal(void)
{
    struct backend *be = fake_backend_new(NULL);
    static const char *const slots[] = { "0-1", "1-2" };
    for (unsigned i = 0; i < 2; i++) {
        struct usb_dev_info d = bt(slots[i], 0x0e8d, 0x3603);
        void *handle = NULL;
        char err[160] = "";
        CHECK(be->ops->claim(be, &d, &handle, err, sizeof(err)) == -EPERM && !handle);
        CHECK(strstr(err, "never claimed"));
    }
    fake_backend_free(be);
}

static void uplink_fallback(void)
{
    struct usb_dev_info ure = device("1-1", 0x0bda, 0x8153, "", 0xff, 2, "ure0");
    struct usb_dev_info disk = device("1-1", 0x0781, 1, "", 8, 2, "umass0");
    static const struct excl_live_if same[] = { { "ue0", "ure0" } }, other[] = { { "wlan0", "wlan0" } },
                                     unknown[] = { { "ue0", "" } };
    CHECK(excl_uplink_fallback(&ure, same, 1));
    CHECK(!excl_uplink_fallback(&ure, other, 1));
    CHECK(excl_uplink_fallback(&ure, unknown, 1)); /* net.ue.0.%parent did not answer */
    CHECK(!excl_uplink_fallback(&disk, unknown, 1));
}

/* The console's three buses (plan 2.1): root hubs on each, one composite radio on the south bridge's. */
static void exclusions(void)
{
    struct usb_dev_info d;
    for (int bus = 0; bus < 3; bus++) {
        char slot[16];
        snprintf(slot, sizeof(slot), "%d-0", bus);
        d = device(slot, 0, 0, "", 9, 1, "uhub0");
        d.cls = 9;
        CHECK(hard(d) == EX_HUB);
    }
    d = bt("1-2", 0x0a12, 0x0001);
    snprintf(d.iface[0].driver, sizeof(d.iface[0].driver), "btts0");
    CHECK(hard(d) == EX_BT_DRIVER);

    CHECK(hard(device("1-1", 0x054c, 0x0ce6, "", 3, 2, "usb_hid0")) == EX_SONY_HID);
    CHECK(hard(device("1-1", 0x054c, 0x1234, "", 8, 2, "umass0")) == EX_NONE); /* a Sony flash drive */
    static const char *const accessories[] = { "hmd0", "hmd_hid1", "hmd2_cam0", "camera_dfu0", "usb_dongle0",
                                               "ujedi_dfu0", "luke0", "mas0", "s3da0" };
    for (size_t i = 0; i < sizeof(accessories) / sizeof(accessories[0]); i++)
        CHECK(hard(device("1-1", 0x1234, 1, "", 0xff, 2, accessories[i])) == EX_SONY_ACCESSORY);
    CHECK(hard(device("1-1", 0x1234, 1, "", 0xff, 2, "umass0")) == EX_NONE);
    CHECK(hard(device("1-1", 0x0951, 0x16a4, "", 8, 2, "umass0")) == EX_NONE);
    d = device("1-1", 0x0951, 0x16a4, "", 8, 2, "umass0");
    d.noperm = true;
    CHECK(hard(d) == EX_NO_PERM);
    d = device("1-1", 0x0bda, 0x8153, "", 0xff, 2, "ure0");
    CHECK(hard(d) == EX_NONE);
    d.uplink = true;
    CHECK(hard(d) == EX_PS5_UPLINK);

    d = device("1-1", 0x0781, 1, "", 8, 2, "umass0");
    d.mounted = true;
    struct excl_env env = { 8, true, true };
    CHECK(exclude_check(&d, &env, false).block == BL_STORAGE_MOUNTED);
    CHECK(exclude_check(&d, &env, true).block == EX_NONE);
    env.free_slots = 0;
    CHECK(exclude_check(&d, &env, true).block == BL_CLAIM_SLOTS);
}

static void export_machine(void)
{
    struct exp_inputs in = { .session_active = true, .matched = true, .settled = true };
    CHECK(export_step(EXP_VISIBLE, &in) == ACT_CLAIM);
    in.settled = false;
    CHECK(export_step(EXP_VISIBLE, &in) == ACT_NONE);
    in.settled = true;
    in.blocked = true;
    CHECK(export_step(EXP_VISIBLE, &in) == ACT_NONE && !strcmp(export_status(EXP_VISIBLE, &in), "blocked"));
    CHECK(export_step(EXP_EXPORTED, &in) == ACT_NONE); /* a block never takes back a claim */
    in.blocked = false;
    CHECK(export_step(EXP_ERROR, &in) == ACT_NONE && !strcmp(export_status(EXP_ERROR, &in), "error"));
    CHECK(export_step(EXP_IMPORTED, &in) == ACT_NONE);
    in.session_active = false;
    CHECK(export_step(EXP_VISIBLE, &in) == ACT_NONE && export_step(EXP_IMPORTED, &in) == ACT_RELEASE);
    in.session_active = true;
    in.matched = false;
    CHECK(export_step(EXP_EXPORTED, &in) == ACT_RELEASE && !strcmp(export_status(EXP_VISIBLE, &in), "visible"));
    in.matched = true;
    in.excluded = true;
    CHECK(export_step(EXP_VISIBLE, &in) == ACT_NONE && export_step(EXP_EXPORTED, &in) == ACT_RELEASE);
}

static void descriptors(void)
{
    /* One interface with alternates 0 (no endpoints) and 1 (a high-bandwidth isochronous IN endpoint). */
    static const uint8_t cfg[] = { 9, 2, 34, 0, 1, 1, 0, 0x80, 50, 9, 4, 3, 0, 0, 14, 2, 0, 0,
                                   9, 4, 3, 1, 1, 14, 2, 0, 0, 7, 5, 0x81, 5, 0x00, 0x14, 1 };
    static struct usb_config c;
    uint8_t alt[USB_MAX_IFACES] = { 0 };
    CHECK(!usb_config_parse(cfg, sizeof(cfg), &c));
    CHECK(c.nifaces == 1 && c.nalts == 2 && c.neps == 1);
    CHECK(usb_config_iface_index(&c, 3) == 0 && usb_config_iface_index(&c, 0) == -1);
    CHECK(!usb_config_ep(&c, alt, 0x81));
    alt[0] = 1;
    const struct usb_ep_desc *ep = usb_config_ep(&c, alt, 0x81);
    CHECK(ep && ep->max_packet == 3072);
    CHECK(usb_config_parse(cfg, 8, &c) == -1);
    for (size_t n = 9; n < sizeof(cfg); n++) {
        uint8_t *cut = malloc(n);
        memcpy(cut, cfg, n);
        usb_config_parse(cut, n, &c); /* truncated input must stay in bounds */
        free(cut);
    }
}

int main(void)
{
    codec();
    rules();
    exclusions();
    radio();
    claim_refusal();
    uplink_fallback();
    export_machine();
    descriptors();
    if (failures) {
        fprintf(stderr, "%d failures\n", failures);
        return 1;
    }
    puts("unit: ok");
    return 0;
}
