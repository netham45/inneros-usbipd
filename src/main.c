/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * usbipd [--config PATH]                      the daemon
 * usbipd [--fake-devices PATH] [--export-all] the Linux build, which serves invented devices
 *
 * The PS5 starts it without arguments or environment.
 */
#include "control.h"
#include "json.h"
#include "server.h"
#include "util.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#if defined(USBIPD_SONY)
#include "sony.h"
#elif defined(__FreeBSD__)
#include "freebsd.h"
#else
#include "fake.h"
#define USBIPD_FAKE_BUILD
#endif

static bool port(const struct json *root, const char *key, uint16_t *out)
{
    const struct json *j = json_get(root, key);
    long v;
    if (!j) return true;
    if (!json_int(j, &v) || v < 1 || v > 65535) return false;
    *out = (uint16_t)v;
    return true;
}

/* A missing file means the defaults. */
static bool load_config(const char *path, struct server_config *cfg)
{
    int err;
    struct json *root = json_parse_file(path, &err);
    if (!root) {
        if (err == ENOENT) return true;
        logmsg("%s: %s", path, strerror(err));
        return false;
    }
    long schema = 0;
    bool ok = root->type == JSON_OBJ && json_int(json_get(root, "schema"), &schema) && schema == 1 &&
              port(root, "control_port", &cfg->control_port) && port(root, "usbip_port", &cfg->usbip_port);
    if (!ok) logmsg("%s: expected {\"schema\":1,\"control_port\":n,\"usbip_port\":n}", path);
    json_free(root);
    return ok;
}

int main(int argc, char **argv)
{
    struct server_config cfg = { USBIPD_USBIP_PORT, USBIPD_CONTROL_PORT, USBIPD_CONTROL_WAIT_MS, false };
    const char *config = getenv("USBIPD_CONFIG");
    const char *devices = getenv("USBIPD_FAKE");
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--config") && i + 1 < argc) {
            config = argv[++i];
#ifdef USBIPD_FAKE_BUILD
        } else if (!strcmp(argv[i], "--fake-devices") && i + 1 < argc) {
            devices = argv[++i];
        } else if (!strcmp(argv[i], "--export-all")) {
            cfg.export_all = true;
            cfg.control_wait_ms = 0;
#endif
        } else {
            logmsg("unknown argument %s", argv[i]);
            return 2;
        }
    }
    if (!load_config(config ? config : USBIPD_CONFIG_PATH, &cfg)) return 2;
#if defined(USBIPD_SONY)
    (void)devices;
    if (ps5_set_cap62()) logmsg("could not raise the capability; restricted devices stay excluded");
    struct backend *be = sony_backend_new();
#elif defined(__FreeBSD__)
    (void)devices;
    struct backend *be = freebsd_backend_new();
#else
    struct backend *be = fake_backend_new(devices);
#endif
    if (!be) {
        logmsg("cannot start the USB backend");
        return 1;
    }
    int rc = server_run(be, &cfg);
#ifdef USBIPD_FAKE_BUILD
    fake_backend_free(be);
#endif
    return rc;
}
