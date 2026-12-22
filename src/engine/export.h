/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The export state machine of one device (plan 5.1):
 *   visible -> claiming -> exported <-> imported -> releasing -> visible, with error beside them.
 * Every poll converges the claimed set to: session running, an enabled rule matches, not excluded, not
 * blocked. An importer that goes away returns the device to exported; the claim stays while that holds. */
#ifndef USBIPD_EXPORT_H
#define USBIPD_EXPORT_H

#include <stdbool.h>

enum exp_state { EXP_VISIBLE, EXP_CLAIMING, EXP_EXPORTED, EXP_IMPORTED, EXP_RELEASING, EXP_ERROR };
enum exp_action { ACT_NONE, ACT_CLAIM, ACT_RELEASE };

struct exp_inputs {
    bool session_active;
    bool matched;  /* an enabled rule matches */
    bool excluded; /* hard exclusion */
    bool blocked;  /* block-class condition; only holds an unclaimed device */
    bool settled;  /* seen unchanged long enough for the host's drivers to have attached */
};

enum exp_action export_step(enum exp_state state, const struct exp_inputs *in);
/* The "state" member of the status reply. */
const char *export_status(enum exp_state state, const struct exp_inputs *in);

#endif
