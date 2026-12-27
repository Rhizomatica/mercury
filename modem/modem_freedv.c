/* FreeDV modem backend — codec2/FreeDV behind the modem_backend_t vtable.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "modem_freedv.h"
#include "freedv_api.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>

/* ctx is the struct freedv *. */
#define FDV(ctx) ((struct freedv *)(ctx))

/* Early termination of LDPC decodes that are going nowhere
 * (docs/LDPC-EARLY-STOP-FINDINGS.md): a frame that fails spends the decoder's
 * whole iteration limit finding that out.  With this on a DATAC1 decode whose
 * count of satisfied parity checks has stalled below 70 % is abandoned; the
 * flag reaches every instance, and the decoder ignores it on the other codes.
 * OFF unless asked for: audio:rx_early_stop in the ini
 * (modem_freedv_set_early_stop(), before the instances are opened) or
 * MERCURY_RX_EARLY_STOP, which wins when set ("1" switches it on, any other
 * value off).  Both are read here, when an instance is opened, never while
 * decoding. */
static atomic_int g_early_stop = 0;

void modem_freedv_set_early_stop(int on)
{
    atomic_store(&g_early_stop, on ? 1 : 0);
}

static int early_stop_setting(void)
{
    const char *e = getenv("MERCURY_RX_EARLY_STOP");
    if (!e || !*e)
        return atomic_load(&g_early_stop);
    return e[0] == '1';
}

/* The instance's decoder (the flat-array one, built at open) for the
 * startup log: its kernel name, or NULL when the instance has no LDPC. */
const char *modem_freedv_ldpc_kernel(void *ctx)
{
    struct freedv *f = FDV(ctx);
    return f ? freedv_get_ldpc_kernel(f) : NULL;
}

/* A cheaper burst acquisition search for the OFDM modes: one transform of
 * the receive window is shared by preamble and postamble, with cached
 * template spectra and a shorter inverse transform.  It makes the same
 * decisions as the stock search except where two coarse candidates are tied
 * to within floating-point rounding, which is why it is off by default.
 * Switch it with audio:rx_acq_fold in the ini
 * (modem_freedv_set_acq_fold(), before the instances are opened) or
 * MERCURY_RX_ACQ_FOLD, which wins when set ("1" switches it on, any other
 * value off).  The setting is read when an instance is opened or the modem
 * starts, never while receiving.  It applies to every OFDM instance opened
 * through this backend -- the pool, the control backend's instance and
 * worker-owned instances -- but not to MFSK, PSK or FSK_LDPC.  An instance
 * whose search grid does not meet the fold's preconditions keeps the stock
 * search.  See docs/ACQ-FOLD-FINDINGS.md. */
static atomic_int g_acq_fold = 0;

void modem_freedv_set_acq_fold(int on)
{
    atomic_store(&g_acq_fold, on ? 1 : 0);
}

int modem_freedv_acq_fold_setting(void)
{
    const char *e = getenv("MERCURY_RX_ACQ_FOLD");
    if (!e || !*e)
        return atomic_load(&g_acq_fold);
    return e[0] == '1';
}

static void *fdv_open(int mode)
{
    /* FSK_LDPC needs an advanced open (was open_freedv_mode_locked in modem.c).
     * All OFDM data modes use the plain open. */
    if (mode == FREEDV_MODE_FSK_LDPC)
    {
        char codename[80] = "H_256_768_22";
        struct freedv_advanced adv = {0, 4, 50, 8000, 750, 250, codename};
        /* no early-stop setting: the rule applies to DATAC1's code only */
        return freedv_open_advanced(mode, &adv);
    }
    struct freedv *f = freedv_open(mode);
    if (f)
    {
        freedv_set_ldpc_early_stop(f, early_stop_setting());
        if (modem_freedv_acq_fold_setting())
            freedv_set_acq_fold_enable(f, 1);
    }
    return f;
}

int modem_freedv_acq_fold_log_line(void *const *ctx, int n, char *line, size_t len)
{
    int enabled = 0, declined = 0;
    size_t bytes = 0;

    for (int i = 0; i < n; i++)
    {
        struct freedv *f = FDV(ctx[i]);
        if (!f || freedv_get_mode(f) == FREEDV_MODE_FSK_LDPC)
            continue;
        if (freedv_get_acq_fold_enable(f))
        {
            enabled++;
            bytes += freedv_get_acq_fold_bytes(f);
        }
        else
            declined++;
    }

    snprintf(line, len,
             "acquisition fold on: enabled on %d of %d OFDM receiver instances in the pool, "
             "%d declined, %zu bytes of heap for it",
             enabled, enabled + declined, declined, bytes);
    return declined;
}

static void fdv_close(void *ctx)                 { if (ctx) freedv_close(FDV(ctx)); }

static void fdv_configure(void *ctx, int frames_per_burst, int verbosity)
{
    freedv_set_frames_per_burst(FDV(ctx), frames_per_burst);
    freedv_set_verbose(FDV(ctx), verbosity);
}

static int fdv_bits_per_frame(void *ctx)   { return freedv_get_bits_per_modem_frame(FDV(ctx)); }
static int fdv_n_tx_samples(void *ctx)     { return freedv_get_n_tx_modem_samples(FDV(ctx)); }
static int fdv_n_max_rx_samples(void *ctx) { return freedv_get_n_max_modem_samples(FDV(ctx)); }
static int fdv_n_nom_samples(void *ctx)    { return freedv_get_n_nom_modem_samples(FDV(ctx)); }
static int fdv_sample_rate(void *ctx)      { return freedv_get_modem_sample_rate(FDV(ctx)); }

static int fdv_bandwidth_hz(void *ctx)
{
    /* nc carriers one symbol rate apart; see freedv_get_modem_bandwidth_hz. */
    return (int)(freedv_get_modem_bandwidth_hz(FDV(ctx)) + 0.5f);
}
static int fdv_get_mode(void *ctx)         { return freedv_get_mode(FDV(ctx)); }
static int fdv_frames_per_burst(void *ctx) { return freedv_get_frames_per_burst(FDV(ctx)); }

static int fdv_preamble_tx(void *ctx, int16_t *out)
{
    return freedv_rawdatapreambletx(FDV(ctx), out);
}

static int fdv_rawdata_tx(void *ctx, int16_t *out, const uint8_t *frame)
{
    freedv_rawdatatx(FDV(ctx), out, (unsigned char *)frame);
    return freedv_get_n_tx_modem_samples(FDV(ctx));
}

static int fdv_postamble_tx(void *ctx, int16_t *out)
{
    return freedv_rawdatapostambletx(FDV(ctx), out);
}

static int fdv_nin(void *ctx) { return freedv_nin(FDV(ctx)); }

static int fdv_rawdata_rx(void *ctx, uint8_t *bytes_out, const int16_t *demod_in)
{
    return (int)freedv_rawdatarx(FDV(ctx), bytes_out, (short *)demod_in);
}

static void fdv_get_stats(void *ctx, int *sync, float *snr)
{
    freedv_get_modem_stats(FDV(ctx), sync, snr);
}

static int  fdv_get_rx_status(void *ctx)      { return freedv_get_rx_status(FDV(ctx)); }
static void fdv_harq_reset(void *ctx)         { freedv_harq_reset(FDV(ctx)); }
static void fdv_set_harq(void *ctx, int on)   { freedv_set_harq(FDV(ctx), on); }
static void fdv_set_crc_seed(void *ctx, uint16_t seed, int accept_plain)
{ freedv_set_crc_seed(FDV(ctx), seed, accept_plain); }
static int  fdv_rx_crc_seeded(void *ctx)      { return freedv_get_rx_crc_seeded(FDV(ctx)); }
static void fdv_unsync(void *ctx)             { freedv_set_sync(FDV(ctx), FREEDV_SYNC_UNSYNC); }
static int  fdv_get_freq_offset(void *ctx, float *hz) { return freedv_get_freq_offset(FDV(ctx), hz); }

const modem_backend_t modem_backend_freedv = {
    .name             = "freedv",
    .open             = fdv_open,
    .close            = fdv_close,
    .configure        = fdv_configure,
    .bits_per_frame   = fdv_bits_per_frame,
    .n_tx_samples     = fdv_n_tx_samples,
    .n_max_rx_samples = fdv_n_max_rx_samples,
    .n_nom_samples    = fdv_n_nom_samples,
    .sample_rate      = fdv_sample_rate,
    .bandwidth_hz     = fdv_bandwidth_hz,
    .get_mode         = fdv_get_mode,
    .frames_per_burst = fdv_frames_per_burst,
    .preamble_tx      = fdv_preamble_tx,
    .rawdata_tx       = fdv_rawdata_tx,
    .postamble_tx     = fdv_postamble_tx,
    .nin              = fdv_nin,
    .rawdata_rx       = fdv_rawdata_rx,
    .get_stats        = fdv_get_stats,
    .get_rx_status    = fdv_get_rx_status,
    .harq_reset       = fdv_harq_reset,
    .set_harq         = fdv_set_harq,
    .unsync           = fdv_unsync,
    .set_crc_seed     = fdv_set_crc_seed,
    .rx_crc_seeded    = fdv_rx_crc_seeded,
    .get_freq_offset  = fdv_get_freq_offset,
};
