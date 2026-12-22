/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "export.h"

enum exp_action export_step(enum exp_state state, const struct exp_inputs *in)
{
    bool wanted = in->session_active && in->matched && !in->excluded;
    switch (state) {
    case EXP_VISIBLE:
        return wanted && !in->blocked && in->settled ? ACT_CLAIM : ACT_NONE;
    case EXP_EXPORTED:
    case EXP_IMPORTED:
        return wanted ? ACT_NONE : ACT_RELEASE;
    default:
        /* claiming and releasing finish on their own; error stays until the rules change or a replug */
        return ACT_NONE;
    }
}

const char *export_status(enum exp_state state, const struct exp_inputs *in)
{
    if (state == EXP_EXPORTED || state == EXP_IMPORTED) return "attached";
    if (in->excluded) return "excluded";
    if (state == EXP_ERROR) return "error";
    if (state == EXP_VISIBLE && in->blocked) return "blocked";
    return in->matched ? "matched" : "visible";
}
