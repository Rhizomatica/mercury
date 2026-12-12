/* FreeDV modem backend — codec2/FreeDV behind the modem_backend_t vtable.
 *
 * A thin 1:1 adapter over the freedv_api: the instance context is the
 * struct freedv *.  This is backend #1; behaviour is identical to the former
 * direct freedv_* calls in modem.c.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef MERCURY_MODEM_FREEDV_H
#define MERCURY_MODEM_FREEDV_H

#include <stddef.h>

#include "modem_backend.h"

extern const modem_backend_t modem_backend_freedv;

/* Early termination of hopeless LDPC decodes (DATAC1 only) for instances
 * opened from now on: 0 = off (default), 1 = on.  Overridden by
 * MERCURY_RX_EARLY_STOP when that is set. */
void modem_freedv_set_early_stop(int on);

/* The instance's LDPC decoder kernel name (the flat-array decoder, built at
 * open), or NULL when this backend context has no LDPC decoder. */
const char *modem_freedv_ldpc_kernel(void *ctx);

/* Folded OFDM burst acquisition for instances opened from now on: 0 = off
 * (default), 1 = on.  Overridden by a non-empty MERCURY_RX_ACQ_FOLD. */
void modem_freedv_set_acq_fold(int on);
int modem_freedv_acq_fold_setting(void);

/* Format the pool's acquisition-fold counts by querying its FreeDV
 * instances; returns the number that declined the fold. */
int modem_freedv_acq_fold_log_line(void *const *ctx, int n, char *line, size_t len);

#endif /* MERCURY_MODEM_FREEDV_H */
