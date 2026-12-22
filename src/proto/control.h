/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Manager <-> usbipd control protocol, version 1.
 *
 * usbipd listens on 127.0.0.1:<control_port> and serves one controller; a second connection is closed. Both
 * directions carry one JSON object per line.
 *
 *   request  {"id":<number|string>,"op":"<op>",...}
 *   reply    {"id":<same>,"ok":true,...}
 *            {"id":<same>,"ok":false,"error":{"code":"<code>","message":"<text>"}}
 *
 *   op       request members                          reply members
 *   hello    "proto":1                                "proto":1,"version":"x.y.z"
 *   status   -                                        "mode":"list"|"serve","slots":{"used":n,"total":n},
 *                                                     "devices":[D...],"exclusions":[{"id","reason"}...]
 *   rules    "session_active":bool,"rules":[R...]     -   (replaces the rule set and the session state)
 *   rescan   -                                        -
 *   quit     -                                        -   (then every claim is released and usbipd exits)
 *
 * usbipd also releases every claim and exits when the controller connection closes, and when no controller
 * connects within USBIPD_CONTROL_WAIT_MS of start.
 *
 * D: {"key":"...","bus":int,"slot":"1-3.2","vid":"046d","pid":"c31c","vendor":"...","product":"...",
 *     "serial":"..." (absent without one),"class":int (bDeviceClass),"speed":"low"|"full"|"high"|"super",
 *     "interfaces":[{"n":int,"class":int,"driver":"usb_hid0" or ""}],
 *     "state":"visible"|"excluded"|"matched"|"attached"|"blocked"|"error",
 *     "excluded":null|{"id","reason"},"blocked":null|{"id","reason"} (also carries the reason of "error"),
 *     "matched_rules":[0-based indexes of every rule in the last "rules" whose criterion matches, enabled or not],
 *     "offer":{"model":{"vid","pid"},"exact":{"vid","pid","serial"}|null,"slot":{"slot"}}}
 *
 * R: {"name":"1..63 chars","enabled":bool,
 *     "match":{"vid":"046d","pid":"c31c"} | {"vid","pid","serial":"1..63 printable ASCII"} | {"slot":"1-3.2"},
 *     "allow_mounted":bool (optional)}; at most USBIPD_MAX_RULES; unknown members are refused.
 *
 * Error codes: "bad_request", "unknown_op", "bad_proto", "bad_rules".
 *
 * Startup file (--config, else $USBIPD_CONFIG, else USBIPD_CONFIG_PATH; a missing file means the defaults):
 *   {"schema":1,"control_port":9643,"usbip_port":3240}
 */
#ifndef USBIPD_CONTROL_H
#define USBIPD_CONTROL_H

#define USBIPD_VERSION "0.1.0"
#define USBIPD_CONTROL_PROTO 1
#define USBIPD_CONTROL_PORT 9643
#define USBIPD_USBIP_PORT 3240
#define USBIPD_LIST_PORT 9644 /* TCP log port of the read-only list ELF */
#define USBIPD_CONFIG_PATH "/data/inneros/run/usbipd.json"
#define USBIPD_CONTROL_WAIT_MS 30000
#define USBIPD_CONTROL_LINE 65536
#define USBIPD_MAX_RULES 32

#endif
