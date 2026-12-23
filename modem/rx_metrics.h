/* Metrics shared by the decoder workers and RX dispatcher.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef RX_METRICS_H_
#define RX_METRICS_H_

#include <stdbool.h>

typedef struct {
    int sync;
    int rx_status;
    float snr_est;
    bool snr_valid;
    bool frame_decoded;
    bool reported;      /* a decoder said its state: without it, sync 0 is no news */
} rx_metrics_accum_t;

static inline void rx_metrics_update(rx_metrics_accum_t *metrics, int sync, float snr,
                                     int rx_status, bool frame_decoded)
{
    if (!metrics)
        return;

    metrics->reported = true;
    if (sync)
        metrics->sync = 1;
    metrics->rx_status |= rx_status;
    if (!frame_decoded)
        return;

    metrics->frame_decoded = true;
    /* An idle worker's 0 dB (or stale estimate) must not outvote a
     * decoded -6 dB on another plane. Keep sync independent of SNR. */
    if (snr > -100.0f && snr < 100.0f && (!metrics->snr_valid || snr > metrics->snr_est))
    {
        metrics->snr_est = snr;
        metrics->snr_valid = true;
    }
}

static inline void rx_metrics_merge(rx_metrics_accum_t *out, const rx_metrics_accum_t *in)
{
    if (in->sync) out->sync = 1;
    out->rx_status |= in->rx_status;
    if (in->snr_valid && (!out->snr_valid || in->snr_est > out->snr_est))
    {
        out->snr_est = in->snr_est;
        out->snr_valid = true;
    }
    if (in->frame_decoded) out->frame_decoded = true;
    if (in->reported) out->reported = true;
}

#endif
