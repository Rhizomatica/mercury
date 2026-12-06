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

#include "modem_backend.h"

extern const modem_backend_t modem_backend_freedv;

/* Early termination of hopeless LDPC decodes (DATAC1 only) for instances
 * opened from now on: 0 = off (default), 1 = on.  Overridden by
 * MERCURY_RX_EARLY_STOP when that is set. */
void modem_freedv_set_early_stop(int on);

/* The flat-array LDPC decoder with its SIMD kernels for instances opened
 * from now on: the same decoded bits and iteration counts, less CPU.
 * 0 = off (default), 1 = on.  Overridden by MERCURY_RX_LDPC_FAST when that
 * is set. */
void modem_freedv_set_ldpc_fast(int on);

/* Whether the configured switch requests the flat decoder, resolved with the
 * same rule used when an instance is opened. */
int modem_freedv_ldpc_fast_requested(void);

/* Report the decoder actually selected for a backend context: -1 when the
 * switch cannot reach it (NULL, no LDPC, or FSK_LDPC), 0 for stock, and 1 for
 * flat.  When kernel is non-NULL, it receives the kernel name on 1 and NULL
 * otherwise. */
int modem_freedv_ldpc_fast_state(void *ctx, const char **kernel);

#endif /* MERCURY_MODEM_FREEDV_H */
