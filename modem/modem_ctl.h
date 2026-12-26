/* The control plane's codec: the control mode, and the short PSK control
 * frame on receive (modem_ctl.c).
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef MERCURY_MODEM_CTL_H
#define MERCURY_MODEM_CTL_H

#include "modem_backend.h"

extern const modem_backend_t modem_backend_ctl;

/* Expose the control codec's FreeDV instance so the pool summary can
 * inspect the control mode's decoder as well. */
void *modem_ctl_freedv_ctx(void *ctx);

/* On the control decoder thread, before nin(). Signed offset at 8 kHz. */
void modem_ctl_after_psk3(void *ctx, int64_t samples_since_decode);

#endif
