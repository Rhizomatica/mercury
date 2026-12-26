/* PSK modem backend -- see modem_psk.h.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <math.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "modem_psk.h"
#include "psk/mpsk.h"
#include "kiss_fftr.h"

/* The codec2 modes come out of their modulators at this peak; this one is
 * scaled to it, so every rung drives the radio to the same peak. */
#define PSK_TX_PEAK 16384.0
/* Samples the receiver takes a call: 20 ms. */
#define PSK_NIN 160

/* The true peak is measured on the frame interpolated TP_UP times (through
 * the spectrum, zero-padded): the 8 kHz samples alone miss what lies
 * between them. */
#define TP_UP 4

typedef struct {
    mpsk_t *m;
    int mode;
    float snr;         /* the last frame's S/N, the burst's in 3 kHz */
    /* tx_psk_true_peak: the interpolation's plans and buffers, made for the
     * first frame sent with it on.  They are megabytes, and the receivers
     * and a station with it off never need them. */
    int tp_n;                       /* the FFT length, >= one frame         */
    kiss_fftr_cfg tp_fw, tp_bw;     /* tp_n forward, TP_UP*tp_n back        */
    float *tp_t;                    /* TP_UP*tp_n samples                   */
    kiss_fft_cpx *tp_X;             /* TP_UP*tp_n/2+1 bins                  */
} psk_modem_t;

/* [audio] tx_psk_true_peak (off): scale a frame to PSK_TX_PEAK at its true
 * peak, not at its largest 8 kHz sample.  The frame is clipped and
 * band-passed (mpsk.c, tx_clip), which leaves the samples flat-topped and the
 * waveform between them higher: 2.21 dB (PSK3) and 2.12 dB (PSKC,
 * test_psk_modem).  At 48 kHz (a simulated-HF bench) PSK bursts peaked at
 * -3.9 dBFS, MFSK ones at -6.5.  A radio driven to its peak power by its
 * loudest frame then sends every other frame about 2 dB under it.  Off: as
 * before. */
static atomic_bool g_true_peak = false;
void modem_psk_set_true_peak(bool on) { atomic_store(&g_true_peak, on); }

static int tp_alloc(psk_modem_t *h)
{
    int n = mpsk_tx_samples(h->m), N = 2;
    while (N < n) N <<= 1;
    h->tp_n = N;
    h->tp_fw = kiss_fftr_alloc(N, 0, NULL, NULL);
    h->tp_bw = kiss_fftr_alloc(TP_UP * N, 1, NULL, NULL);
    h->tp_t = calloc((size_t)(TP_UP * N), sizeof(float));
    h->tp_X = calloc((size_t)(TP_UP * N / 2 + 1), sizeof(kiss_fft_cpx));
    return (h->tp_fw && h->tp_bw && h->tp_t && h->tp_X) ? 0 : -1;
}

static void tp_free(psk_modem_t *h)
{
    kiss_fftr_free(h->tp_fw); kiss_fftr_free(h->tp_bw);
    free(h->tp_t); free(h->tp_X);
    h->tp_fw = h->tp_bw = NULL; h->tp_t = NULL; h->tp_X = NULL;
}

/* Out of memory, the frame goes out as with the setting off. */
static bool tp_ready(psk_modem_t *h)
{
    if (h->tp_X) return true;
    if (tp_alloc(h) == 0) return true;
    tp_free(h);
    return false;
}

/* The frame's peak between its samples, on its own scale. */
static double tp_measure(psk_modem_t *h, const int16_t *x, int n)
{
    const int N = h->tp_n, M = TP_UP * N;
    float *t = h->tp_t;
    kiss_fft_cpx *X = h->tp_X;
    for (int i = 0; i < N; i++) t[i] = i < n ? (float)x[i] : 0.0f;
    kiss_fftr(h->tp_fw, t, X);
    X[N / 2].r *= 0.5f; X[N / 2].i *= 0.5f;      /* the Nyquist bin, split */
    for (int k = N / 2 + 1; k <= M / 2; k++) X[k].r = X[k].i = 0.0f;
    kiss_fftri(h->tp_bw, X, t);
    double pk = 0.0;
    for (int i = 0; i < TP_UP * n; i++) if (fabs(t[i]) > pk) pk = fabs(t[i]);
    return pk / N;                               /* both transforms unscaled */
}

/* The marker estimate (mpsk_rx's *snr_db, from the markers' phase noise;
 * the control frame's, on the same carriers, read the same way)
 * against the burst's S/N in 3 kHz on white noise (utils/psk_sweep psk3, 80
 * frames a point; the burst goes out 1.4 dB under a carrier at its peak),
 * so the reading is on the scale the OFDM rungs report.  Outside the knots,
 * the nearest knot's offset. */
static const float RAW_KNOT[]   = { 5.9f, 6.6f, 7.3f, 8.0f, 8.7f, 9.5f, 10.4f, 11.2f, 12.1f, 13.0f, 13.9f, 14.8f, 15.7f, 16.6f };
static const float BURST_KNOT[] = { -6.4f, -5.4f, -4.4f, -3.4f, -2.4f, -1.4f, -0.4f, 0.6f, 1.6f, 2.6f, 3.6f, 4.6f, 5.6f, 6.6f };
#define NKNOT ((int)(sizeof(RAW_KNOT) / sizeof(RAW_KNOT[0])))

static float burst_snr(float raw)
{
    if (raw <= RAW_KNOT[0]) return raw + BURST_KNOT[0] - RAW_KNOT[0];
    if (raw >= RAW_KNOT[NKNOT - 1]) return raw + BURST_KNOT[NKNOT - 1] - RAW_KNOT[NKNOT - 1];
    int i = 1;
    while (RAW_KNOT[i] < raw) i++;
    float t = (raw - RAW_KNOT[i - 1]) / (RAW_KNOT[i] - RAW_KNOT[i - 1]);
    return BURST_KNOT[i - 1] + t * (BURST_KNOT[i] - BURST_KNOT[i - 1]);
}

static void *psk_be_open(int mode)
{
    if (!mercury_mode_is_psk(mode)) return NULL;
    psk_modem_t *h = calloc(1, sizeof(*h));
    if (!h) return NULL;
    h->mode = mode;
    h->m = mpsk_open(mpsk_level_index(mode == MERCURY_MODE_PSKC ? "pskc" : "psk3"));
    if (!h->m) { free(h); return NULL; }
    mpsk_rx_reset(h->m);
    return h;
}

static void psk_be_close(void *ctx)
{
    psk_modem_t *h = ctx;
    if (!h) return;
    tp_free(h);
    mpsk_close(h->m);
    free(h);
}

static void psk_be_configure(void *ctx, int frames_per_burst, int verbosity)
{
    (void)ctx; (void)frames_per_burst; (void)verbosity;   /* one frame a burst */
}

static int psk_be_bits_per_frame(void *ctx)    { return 8 * mpsk_frame_bytes(((psk_modem_t *)ctx)->m); }
static int psk_be_n_tx_samples(void *ctx)      { return mpsk_tx_samples(((psk_modem_t *)ctx)->m); }
static int psk_be_n_max_rx_samples(void *ctx)  { (void)ctx; return 2 * PSK_NIN; }
static int psk_be_n_nom_samples(void *ctx)     { return psk_be_n_tx_samples(ctx); }
static int psk_be_sample_rate(void *ctx)       { (void)ctx; return MPSK_FS; }
static int psk_be_get_mode(void *ctx)          { return ((psk_modem_t *)ctx)->mode; }
static int psk_be_frames_per_burst(void *ctx)  { (void)ctx; return 1; }

/* The outer carriers' centres, plus a symbol rate. */
static int psk_be_bandwidth_hz(void *ctx)
{
    const mpsk_level_t *l = mpsk_level(((psk_modem_t *)ctx)->m);
    return l->fc[l->nc - 1] - l->fc[0] + MPSK_FS / MPSK_SPS;
}

static int psk_be_preamble_tx(void *ctx, int16_t *out)  { (void)ctx; (void)out; return 0; }
static int psk_be_postamble_tx(void *ctx, int16_t *out) { (void)ctx; (void)out; return 0; }

static int psk_be_rawdata_tx(void *ctx, int16_t *out, const uint8_t *frame)
{
    psk_modem_t *h = ctx;
    int n = mpsk_modulate_raw(h->m, frame, out, PSK_TX_PEAK);
    if (n > 0 && atomic_load(&g_true_peak) && tp_ready(h)) {
        double pk = tp_measure(h, out, n);
        if (pk > PSK_TX_PEAK) {
            double g = PSK_TX_PEAK / pk;
            for (int i = 0; i < n; i++) out[i] = (int16_t)lrint(out[i] * g);
        }
    }
    return n;
}

static int psk_be_nin(void *ctx) { (void)ctx; return PSK_NIN; }

static int psk_be_rawdata_rx(void *ctx, uint8_t *bytes_out, const int16_t *demod_in)
{
    psk_modem_t *h = ctx;
    int found = 0;
    float raw = 0.0f;
    int ok = mpsk_rx(h->m, demod_in, PSK_NIN, bytes_out, &found, &raw);
    if (found) h->snr = burst_snr(raw);
    return ok ? mpsk_frame_bytes(h->m) : 0;
}

/* Never in sync: a frame is found only once it has ended, so the found
 * flag says nothing about what is on the air now, and the modem takes a
 * sync that rises without a frame for a preamble caught -- a hold of a
 * whole frame's airtime on a channel that was already clear (on the
 * control plane, 2 s of a probe's answer slot lost, Go harness). */
static void psk_be_get_stats(void *ctx, int *sync, float *snr)
{
    psk_modem_t *h = ctx;
    if (sync) *sync = 0;
    if (snr) *snr = h->snr;
}

static int psk_be_get_rx_status(void *ctx) { (void)ctx; return 0; }

static void psk_be_unsync(void *ctx) { mpsk_rx_reset(((psk_modem_t *)ctx)->m); }

static void psk_be_set_crc_seed(void *ctx, uint16_t seed, int accept_plain)
{
    mpsk_set_crc_seed(((psk_modem_t *)ctx)->m, seed, accept_plain);
}

static int psk_be_rx_crc_seeded(void *ctx) { return mpsk_rx_seeded(((psk_modem_t *)ctx)->m); }

const modem_backend_t modem_backend_psk = {
    .name             = "psk",
    .open             = psk_be_open,
    .close            = psk_be_close,
    .configure        = psk_be_configure,
    .bits_per_frame   = psk_be_bits_per_frame,
    .n_tx_samples     = psk_be_n_tx_samples,
    .n_max_rx_samples = psk_be_n_max_rx_samples,
    .n_nom_samples    = psk_be_n_nom_samples,
    .sample_rate      = psk_be_sample_rate,
    .bandwidth_hz     = psk_be_bandwidth_hz,
    .get_mode         = psk_be_get_mode,
    .frames_per_burst = psk_be_frames_per_burst,
    .preamble_tx      = psk_be_preamble_tx,
    .rawdata_tx       = psk_be_rawdata_tx,
    .postamble_tx     = psk_be_postamble_tx,
    .nin              = psk_be_nin,
    .rawdata_rx       = psk_be_rawdata_rx,
    .get_stats        = psk_be_get_stats,
    .get_rx_status    = psk_be_get_rx_status,
    .unsync           = psk_be_unsync,
    .set_crc_seed     = psk_be_set_crc_seed,
    .rx_crc_seeded    = psk_be_rx_crc_seeded,
};
