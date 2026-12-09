/*
 * Folded-spectrum OFDM burst acquisition verification
 *
 * On an idle receiver listening for bursts, ofdm_sync_search ->
 * burst_acquisition_detector -> est_timing_and_freq dominates the work, with
 * most of it inside kiss_fft (46 transforms of 3200 points per search on
 * DATAC16 / DATAC15).  The folded path caches the template spectra, transforms
 * the receive window once for both preamble and postamble, and folds the
 * product spectrum by tstep before an (nfft/tstep)-pt inverse FFT.
 *
 * Acquisition sets the fringe floor of every burst data mode: a fast path that
 * silently picked a different correlation peak -- or only agreed on clean
 * bursts -- would lose sensitivity where it matters most.  Unlike an integer
 * rewrite, folding changes floating-point addition order, so the peak metric
 * may differ at single-precision rounding (~1e-6) while making the same sync
 * decisions.  This test checks:
 *  (1) with the switch off, window outputs are bitwise equal to the per-mode
 *      hashes (acq_fold_golden below) of the records of the unmodified library,
 *      taken before the change;
 *  (2) with the switch on, over >5000 windows spanning noise levels, low/high
 *      SNRs, arbitrary sample alignments, frequency offsets inside/between/
 *      outside the +-50 Hz grid, and fallback configurations, every window
 *      record (timing_mx, foff, ct_est, timing_valid) is bitwise equal to the
 *      switch-off record, except windows where the double-precision reference
 *      shows a genuine near tie at the coarse stage (the reference correlation
 *      at the fold's pick within 1e-5 relative of its maximum); those are
 *      counted and printed, at most 3 are tolerated (a paired run over
 *      1,010,642 windows found one), and anything else fails;
 *  (3) end-to-end freedv_rawdatarx call sequences over long multi-burst
 *      streams match call for call and byte for byte.
 *
 * To regenerate acq_fold_golden[], build this file against the unmodified
 * library with -DACQ_FOLD_REFERENCE_BUILD (so that none of the new code is
 * referenced) and run it with ACQ_FOLD_GOLDEN_WRITE=1 in the environment: it
 * prints the table (one line per mode: window count and hash) instead of
 * testing; paste it over acq_fold_golden[].  The hash is FNV-1a 64 over the
 * four fields of each window as four little-endian bytes.  Comparison is done
 * only on x86-64 with SSE arithmetic, without fused multiply-add and without
 * fast-math; elsewhere it prints a SKIP line.
 */

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "unity.h"
#include "freedv_api.h"
#include "freedv_api_internal.h"
#include "codec2_ofdm.h"
#include "ofdm_internal.h"

#define FS 8000
#define ACQ_PI 3.14159265358979323846
#define PEAK_AMP 4000.0

void setUp(void) {}
void tearDown(void) {}

static double urand(uint64_t *state)
{
    uint64_t x = *state;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    *state = x;
    return (double)((x * 2685821657736338717ULL) >> 11) / 9007199254740992.0;
}

static double gauss(uint64_t *state)
{
    double u = urand(state);
    double v = urand(state);
    if (u < 1e-300) u = 1e-300;
    return sqrt(-2.0 * log(u)) * cos(2.0 * ACQ_PI * v);
}

static short clamp_s16(double v)
{
    if (v >  32767.0) v =  32767.0;
    if (v < -32768.0) v = -32768.0;
    return (short)lrint(v);
}

static uint32_t f32_bits(float v)
{
    uint32_t u = 0;
    memcpy(&u, &v, sizeof(u));
    return u;
}

static void set_fold_enable(struct OFDM *o, bool en)
{
#ifdef ACQ_FOLD_REFERENCE_BUILD
    (void)o;
    (void)en;
#else
    ofdm_set_acq_fold_enable(o, en);
#endif
}

/* Shift a real passband burst in frequency by foff_hz using a 255-tap
 * Blackman-windowed Type-III Hilbert FIR to form the analytic signal
 * z[i] = x[i] + j * x_hat[i], then taking Re(z[i] * exp(j 2 pi foff_hz i/FS)).
 * Exploits odd-tap sparsity and antisymmetry h[m] = -h[-m]. */
static void shift_burst_hilbert(double *sig, int n, double foff_hz)
{
    enum { HILB_TAPS = 255, HILB_HALF = 127 };
    if (foff_hz == 0.0 || n <= 0) return;

    double h[HILB_HALF + 1];
    for (int m = 0; m <= HILB_HALF; m++) {
        if ((m & 1) == 0) {
            h[m] = 0.0;
        } else {
            int k = HILB_HALF + m;
            double w = 0.42
                     - 0.50 * cos(2.0 * ACQ_PI * (double)k / (double)(HILB_TAPS - 1))
                     + 0.08 * cos(4.0 * ACQ_PI * (double)k / (double)(HILB_TAPS - 1));
            h[m] = w * (2.0 / (ACQ_PI * (double)m));
        }
    }

    double *out = (double *)malloc(sizeof(double) * (size_t)n);
    TEST_ASSERT_NOT_NULL(out);

    for (int i = 0; i < n; i++) {
        double im = 0.0;
        for (int m = 1; m <= HILB_HALF; m += 2) {
            double xm = (i - m >= 0) ? sig[i - m] : 0.0;
            double xp = (i + m <  n) ? sig[i + m] : 0.0;
            im += h[m] * (xm - xp);
        }
        double theta = 2.0 * ACQ_PI * foff_hz * (double)i / (double)FS;
        out[i] = sig[i] * cos(theta) - im * sin(theta);
    }

    memcpy(sig, out, sizeof(double) * (size_t)n);
    free(out);
}

/* Build one clean burst (preamble + 1 packet + postamble, optionally omitting
 * the preamble so postamble acquisition is exercised directly), normalised to
 * PEAK_AMP and shifted by foff_hz.  *sigma_out gets the AWGN standard
 * deviation for snr_db (SNR3k). */
static int make_clean_shifted_burst(struct freedv *tx, double snr_db,
                                    double foff_hz, bool skip_preamble,
                                    uint64_t *rng, double **burst_out,
                                    unsigned char *payload_out,
                                    double *sigma_out)
{
    int nbytes = freedv_get_bits_per_modem_frame(tx) / 8;
    int ntx    = freedv_get_n_tx_modem_samples(tx);
    int npre   = freedv_get_n_tx_preamble_modem_samples(tx);
    int npost  = freedv_get_n_tx_postamble_modem_samples(tx);

    short *raw = (short *)malloc(sizeof(short) * (size_t)(npre + ntx + npost + 8));
    unsigned char *pay = (unsigned char *)malloc((size_t)nbytes);
    TEST_ASSERT_NOT_NULL(raw);
    TEST_ASSERT_NOT_NULL(pay);

    for (int i = 0; i < nbytes - 2; i++)
        pay[i] = (unsigned char)(urand(rng) * 256.0);
    uint16_t crc = freedv_gen_crc16(pay, nbytes - 2);
    pay[nbytes - 2] = (unsigned char)(crc >> 8);
    pay[nbytes - 1] = (unsigned char)(crc & 0xff);
    if (payload_out != NULL)
        memcpy(payload_out, pay, (size_t)nbytes);

    int k = 0;
    k += freedv_rawdatapreambletx(tx, raw + k);
    freedv_rawdatatx(tx, raw + k, pay);
    k += ntx;
    k += freedv_rawdatapostambletx(tx, raw + k);

    double ps = 0.0, pk = 0.0;
    for (int i = 0; i < k; i++) {
        double v = (double)raw[i];
        ps += v * v;
        if (fabs(v) > pk) pk = fabs(v);
    }
    ps /= (double)k;
    double g = PEAK_AMP / pk;
    ps *= g * g;
    *sigma_out = sqrt(ps / (pow(10.0, snr_db / 10.0) * (3000.0 / (FS / 2.0))));

    int start = skip_preamble ? npre : 0;
    int len = k - start;
    double *sig = (double *)malloc(sizeof(double) * (size_t)len);
    TEST_ASSERT_NOT_NULL(sig);
    for (int i = 0; i < len; i++)
        sig[i] = (double)raw[start + i] * g;

    shift_burst_hilbert(sig, len, foff_hz);

    free(pay);
    free(raw);
    *burst_out = sig;
    return len;
}

typedef struct {
    const char *name;
    int mode;
    float fstep_override; /* 0 = stock, >0 = custom coarse step */
    int noise_frames_per_sigma;
    int n_bursts;
    bool must_fold;
} mode_case_t;

typedef struct {
    uint32_t mx_bits;
    uint32_t foff_bits;
    int32_t  ct_est;
    int32_t  timing_valid;
} win_rec_t;

typedef struct {
    int nfft;
    unsigned long fold_used;
    size_t fold_bytes;
    unsigned n_wins;
    unsigned diff_wins;
    unsigned near_tie_wins;
    unsigned other_diff_wins;
    unsigned coarse_wins_checked;
    unsigned coarse_diff_tf;
    unsigned coarse_non_tie_diff;
    double   coarse_max_rel_mx;
} run_meta_t;

#ifndef ACQ_FOLD_REFERENCE_BUILD
/* Independent double-precision brute-force coarse correlation reference on the
 * exact window &o->rxbuf[st] used by ofdm_sync_search_burst.  If fold_t/fold_f
 * are queried, *corr_at_fold_out receives the reference |corr| at that (t, f)
 * point so near-tie candidates can be inspected directly.
 *
 * Coarse mx from the folded path uses single-precision 3200-pt / 800-pt FFTs,
 * so single-precision FFT rounding (~1e-6 typical) separates it from this
 * double-precision reference, and on i386 with x87 excess precision the figures
 * can differ slightly from x86-64's; 1e-4 relative tolerance covers this while
 * catching any scaling, bin-shift, or folding defect. */
static void ref_coarse_double(const struct OFDM *o, int st,
                              const COMP *known, int fold_t, float fold_f,
                              int *ref_t_out, float *ref_f_out,
                              double *ref_mx_out, double *ref_corr_out,
                              double *corr_at_fold_out)
{
    const int Npsam = o->samplesperframe;
    const int Nrx   = 2 * Npsam;
    const int Ncorr = Nrx - Npsam + 1;
    const int tstep = 4;
    const COMP *rx  = (const COMP *)(const void *)&o->rxbuf[st];

    double max_corr = 0.0;
    int best_t = 0;
    float best_f = 0.0f;
    double fold_corr = -1.0;

    for (float f = o->fmin; f <= o->fmax; f += o->freq_search_step) {
        double w = 2.0 * ACQ_PI * (double)f / (double)o->fs;
        double d_re = cos(w);
        double d_im = sin(w);

        for (int t = 0; t < Ncorr; t += tstep) {
            double p_re = 1.0, p_im = 0.0;
            double acc_re = 0.0, acc_im = 0.0;
            for (int i = 0; i < Npsam; i++) {
                double kr = (double)known[i].real;
                double ki = (double)known[i].imag;
                /* g[i] = known[i] * exp(j w i); accumulate rx[t+i] * conj(g[i]) */
                double gr = kr * p_re - ki * p_im;
                double gi = kr * p_im + ki * p_re;
                double rr = (double)rx[t + i].real;
                double ri = (double)rx[t + i].imag;
                acc_re += rr * gr + ri * gi;
                acc_im += ri * gr - rr * gi;

                double nr = p_re * d_re - p_im * d_im;
                double ni = p_re * d_im + p_im * d_re;
                p_re = nr;
                p_im = ni;
            }
            double c = hypot(acc_re, acc_im);
            if (c > max_corr) {
                max_corr = c;
                best_t = t;
                best_f = f;
            }
            if (t == fold_t && f == fold_f) {
                fold_corr = c;
            }
        }
    }

    double mag1 = 0.0, mag2 = 0.0;
    for (int i = 0; i < Npsam; i++) {
        double kr = (double)known[i].real;
        double ki = (double)known[i].imag;
        double rr = (double)rx[best_t + i].real;
        double ri = (double)rx[best_t + i].imag;
        mag1 += kr * kr + ki * ki;
        mag2 += rr * rr + ri * ri;
    }

    *ref_t_out = best_t;
    *ref_f_out = best_f;
    *ref_mx_out = (max_corr * max_corr) / (mag1 * mag2 + 1e-12);
    *ref_corr_out = max_corr;
    *corr_at_fold_out = fold_corr;
}
#endif /* !ACQ_FOLD_REFERENCE_BUILD */

/* Build a deterministic stream combining noise-only segments at four RMS
 * levels and bursts across SNRs, frequency offsets, and sample alignments. */
static short *build_mode_stream(const mode_case_t *mc, uint64_t seed,
                                int *total_samples_out)
{
    const double noise_sigmas[4] = { 30.0, 300.0, 3000.0, 12000.0 };
    const double snrs_db[6] = { -14.0, -10.0, -6.0, -2.0, 4.0, 10.0 };
    const double foffs_hz[15] = {
        -60.0, -55.0, -52.5, -50.0, -47.3, -25.0, -2.5, 0.0,
          1.7,  22.5,  47.3,  50.0,  52.5,  55.0,  60.0
    };

    struct freedv *tx = freedv_open(mc->mode);
    TEST_ASSERT_NOT_NULL(tx);
    freedv_set_frames_per_burst(tx, 1);

    int spf   = ofdm_get_samples_per_frame(tx->ofdm);
    int ntx   = freedv_get_n_tx_modem_samples(tx);
    int npre  = freedv_get_n_tx_preamble_modem_samples(tx);
    int npost = freedv_get_n_tx_postamble_modem_samples(tx);
    int max_burst = npre + ntx + npost + 8;

    size_t cap = (size_t)(4 * mc->noise_frames_per_sigma * spf)
               + (size_t)mc->n_bursts * (size_t)(max_burst + 3 * spf + 8)
               + (size_t)(4 * spf);
    short *audio = (short *)malloc(sizeof(short) * cap);
    TEST_ASSERT_NOT_NULL(audio);

    uint64_t rng = seed;
    size_t pos = 0;

    for (int s = 0; s < 4; s++) {
        int seg = mc->noise_frames_per_sigma * spf;
        for (int i = 0; i < seg; i++)
            audio[pos++] = clamp_s16(noise_sigmas[s] * gauss(&rng));
    }

    double last_sigma = 300.0;
    for (int b = 0; b < mc->n_bursts; b++) {
        double snr = snrs_db[b % 6];
        double foff = foffs_hz[(b * 7 + b / 6) % 15];
        bool skip_pre = (b % 7 == 6);
        double *clean = NULL;
        double sigma = 0.0;
        int blen = make_clean_shifted_burst(tx, snr, foff, skip_pre, &rng,
                                            &clean, NULL, &sigma);
        last_sigma = sigma;

        /* Vary the gap across [0, spf) and all 4 sub-tstep alignments. */
        int gap = 2 * spf + ((b * 137) % spf) + (b & 3);
        TEST_ASSERT_TRUE(pos + (size_t)gap + (size_t)blen < cap);
        for (int i = 0; i < gap; i++)
            audio[pos++] = clamp_s16(sigma * gauss(&rng));
        for (int i = 0; i < blen; i++)
            audio[pos++] = clamp_s16(clean[i] + sigma * gauss(&rng));
        free(clean);
    }

    int tail = 2 * spf;
    TEST_ASSERT_TRUE(pos + (size_t)tail <= cap);
    for (int i = 0; i < tail; i++)
        audio[pos++] = clamp_s16(last_sigma * gauss(&rng));

    freedv_close(tx);
    *total_samples_out = (int)pos;
    return audio;
}

/* Drive ofdm_sync_search_shorts directly on a fresh receiver without ever
 * calling the demodulator.  When a postamble detection backs rxbufst up and
 * sets nin = 0 (normally consumed by the demodulator and reset by the state
 * machine), restore rxbufst and nin after recording the window's outputs so
 * the search advances cleanly through the stream. */
static win_rec_t *run_window_stream(const mode_case_t *mc, bool fold_en,
                                    const short *audio, int total_samples,
                                    run_meta_t *meta,
                                    const win_rec_t *off_recs)
{
    struct freedv *f = freedv_open(mc->mode);
    TEST_ASSERT_NOT_NULL(f);
    freedv_set_frames_per_burst(f, 1);
    struct OFDM *o = f->ofdm;
    if (mc->fstep_override > 0.0f)
        ofdm_set_freq_search_step(o, mc->fstep_override);
    set_fold_enable(o, fold_en);

    int spf = ofdm_get_samples_per_frame(o);
    size_t chunk_cap = (size_t)(3 * spf + 64);
    short *chunk = (short *)malloc(sizeof(short) * chunk_cap);
    TEST_ASSERT_NOT_NULL(chunk);

    size_t cap = (size_t)(total_samples / (spf > 0 ? spf : 1) + 64);
    win_rec_t *recs = (win_rec_t *)malloc(sizeof(win_rec_t) * cap);
    TEST_ASSERT_NOT_NULL(recs);

    memset(meta, 0, sizeof(*meta));

    unsigned n_wins = 0;
    int pos = 0;
    while (pos < total_samples) {
        int nin = ofdm_get_nin(o);
        TEST_ASSERT_TRUE(nin > 0 && (size_t)nin <= chunk_cap);
        if (pos + nin > total_samples) break;
        memcpy(chunk, audio + pos, sizeof(short) * (size_t)nin);
        pos += nin;

#ifndef ACQ_FOLD_REFERENCE_BUILD
        /* Capture the pre-search rxbufst (a postamble hit mutates rxbufst) and
         * fold counter so we know the exact window st the search evaluated. */
        int st_used = o->rxbufst + o->m + o->ncp + o->samplesperframe;
        unsigned long prev_fold_used = o->acq_fold_used;
#endif

        (void)ofdm_sync_search_shorts(o, chunk, 1.0f);

        /* Record the window output immediately so the coarse reference check
         * can inspect any discrepancy against off_recs[n_wins] on the spot. */
        win_rec_t cur_rec;
        cur_rec.mx_bits      = f32_bits(o->timing_mx);
        cur_rec.foff_bits    = f32_bits(o->foff_est_hz);
        cur_rec.ct_est       = (int32_t)o->ct_est;
        cur_rec.timing_valid = (int32_t)o->timing_valid;

#ifdef ACQ_FOLD_REFERENCE_BUILD
        (void)off_recs;
#else
        bool rec_diff = (off_recs != NULL &&
                         memcmp(&cur_rec, &off_recs[n_wins], sizeof(win_rec_t)) != 0);
        if (rec_diff)
            meta->diff_wins++;

        bool fold_ran = (fold_en && o->acq_fold_used > prev_fold_used);
        if (fold_ran && ((n_wins % 8u) == 0u || rec_diff)) {
            /* Check every 8th window as a periodic sample, plus every window
             * whose output record differs from off_recs; count each evaluated
             * window once even when both conditions hold. */
            meta->coarse_wins_checked++;
            bool win_tf_diff = false;
            bool all_passes_within_tie = true;
            double worst_gap = 0.0;
            const COMP *knowns[2] = { o->tx_preamble, o->tx_postamble };
            const char *tags[2]   = { "pre", "post" };
            int n_pass = o->postambledetectoren ? 2 : 1;
            const char *passes_str = (n_pass == 2) ? "pre+post" : "pre";
            if (!o->postambledetectoren) {
                TEST_ASSERT_EQUAL_INT(0, o->acq_fold_coarse_t[1]);
                TEST_ASSERT_EQUAL_UINT32(f32_bits(0.0f),
                                         f32_bits(o->acq_fold_coarse_f[1]));
                TEST_ASSERT_EQUAL_UINT32(f32_bits(0.0f),
                                         f32_bits(o->acq_fold_coarse_mx[1]));
            }
            for (int p = 0; p < n_pass; p++) {
                int fold_t = o->acq_fold_coarse_t[p];
                float fold_f = o->acq_fold_coarse_f[p];
                float fold_mx = o->acq_fold_coarse_mx[p];
                int ref_t = 0;
                float ref_f = 0.0f;
                double ref_mx = 0.0, ref_corr = 0.0, fold_corr = 0.0;
                ref_coarse_double(o, st_used, knowns[p], fold_t, fold_f,
                                  &ref_t, &ref_f, &ref_mx, &ref_corr,
                                  &fold_corr);

                double rel_mx = 0.0;
                if (ref_mx > 0.0) {
                    rel_mx = fabs((double)fold_mx - ref_mx) / ref_mx;
                    if (rel_mx > meta->coarse_max_rel_mx)
                        meta->coarse_max_rel_mx = rel_mx;
                } else {
                    TEST_ASSERT_EQUAL_FLOAT(0.0f, fold_mx);
                }

                double rel_gap = (ref_corr > 0.0 && fold_corr >= 0.0)
                    ? fabs(ref_corr - fold_corr) / ref_corr
                    : 1.0;
                if (rel_gap > worst_gap)
                    worst_gap = rel_gap;
                bool pass_within_tie =
                    (ref_corr > 0.0 && fold_corr >= 0.0 && rel_gap < 1e-5);
                if (!pass_within_tie)
                    all_passes_within_tie = false;

                if (fold_t != ref_t || f32_bits(fold_f) != f32_bits(ref_f)) {
                    win_tf_diff = true;
                    printf("  [coarse-diff] mode=%s win=%u %s "
                           "ref=(t=%d f=%.2f |corr|=%.8e) "
                           "fold=(t=%d f=%.2f |corr|=%.8e) rel_gap=%.3e\n",
                           mc->name, n_wins, tags[p],
                           ref_t, (double)ref_f, ref_corr,
                           fold_t, (double)fold_f, fold_corr, rel_gap);
                    if (!pass_within_tie)
                        meta->coarse_non_tie_diff++;
                }
            }
            if (win_tf_diff)
                meta->coarse_diff_tf++;

            if (rec_diff) {
                /* Fine search code is shared by both paths, so a different
                 * final record is an accepted near tie when, for every pass
                 * evaluated, the reference correlation at the fold's coarse
                 * (t, f) is within 1e-5 relative of the reference maximum
                 * (including gap 0 when the stock path flipped on a tie while
                 * the fold's pick matched the double reference). */
                float mx_off = 0.0f, mx_on = 0.0f;
                float foff_off = 0.0f, foff_on = 0.0f;
                memcpy(&mx_off,   &off_recs[n_wins].mx_bits,   sizeof(float));
                memcpy(&mx_on,    &cur_rec.mx_bits,            sizeof(float));
                memcpy(&foff_off, &off_recs[n_wins].foff_bits, sizeof(float));
                memcpy(&foff_on,  &cur_rec.foff_bits,          sizeof(float));
                if (all_passes_within_tie) {
                    meta->near_tie_wins++;
                    printf("  [near-tie] mode=%s win=%u "
                           "off=(ct=%d foff=%.2f mx=%.8e valid=%d) "
                           "on=(ct=%d foff=%.2f mx=%.8e valid=%d) "
                           "passes=%s rel_gap=%.3e\n",
                           mc->name, n_wins,
                           (int)off_recs[n_wins].ct_est, (double)foff_off,
                           (double)mx_off, (int)off_recs[n_wins].timing_valid,
                           (int)cur_rec.ct_est, (double)foff_on,
                           (double)mx_on, (int)cur_rec.timing_valid,
                           passes_str, worst_gap);
                } else {
                    meta->other_diff_wins++;
                    printf("  [win-defect] mode=%s win=%u "
                           "off=(ct=%d foff=%.2f mx=%.8e valid=%d) "
                           "on=(ct=%d foff=%.2f mx=%.8e valid=%d) "
                           "passes=%s rel_gap=%.3e\n",
                           mc->name, n_wins,
                           (int)off_recs[n_wins].ct_est, (double)foff_off,
                           (double)mx_off, (int)off_recs[n_wins].timing_valid,
                           (int)cur_rec.ct_est, (double)foff_on,
                           (double)mx_on, (int)cur_rec.timing_valid,
                           passes_str, worst_gap);
                }
            }
        } else if (rec_diff) {
            /* Fallback windows do not take the fold path and must match off
             * bit for bit; any difference without folding is a defect. */
            float mx_off = 0.0f, mx_on = 0.0f;
            float foff_off = 0.0f, foff_on = 0.0f;
            memcpy(&mx_off,   &off_recs[n_wins].mx_bits,   sizeof(float));
            memcpy(&mx_on,    &cur_rec.mx_bits,            sizeof(float));
            memcpy(&foff_off, &off_recs[n_wins].foff_bits, sizeof(float));
            memcpy(&foff_on,  &cur_rec.foff_bits,          sizeof(float));
            meta->other_diff_wins++;
            printf("  [win-defect] mode=%s win=%u "
                   "off=(ct=%d foff=%.2f mx=%.8e valid=%d) "
                   "on=(ct=%d foff=%.2f mx=%.8e valid=%d) "
                   "pass=none rel_gap=%.3e\n",
                   mc->name, n_wins,
                   (int)off_recs[n_wins].ct_est, (double)foff_off,
                   (double)mx_off, (int)off_recs[n_wins].timing_valid,
                   (int)cur_rec.ct_est, (double)foff_on,
                   (double)mx_on, (int)cur_rec.timing_valid,
                   0.0);
        }
#endif

        if (n_wins == cap) {
            cap *= 2;
            recs = (win_rec_t *)realloc(recs, sizeof(win_rec_t) * cap);
            TEST_ASSERT_NOT_NULL(recs);
        }
        recs[n_wins] = cur_rec;
        n_wins++;

        if (o->nin <= 0 || o->rxbufst != o->nrxbufhistory) {
            o->rxbufst = o->nrxbufhistory;
            o->nin = o->samplesperframe;
        }
    }

    meta->nfft = o->acq_nfft;
#ifdef ACQ_FOLD_REFERENCE_BUILD
    meta->fold_used  = 0;
    meta->fold_bytes = 0;
#else
    meta->fold_used  = o->acq_fold_used;
    meta->fold_bytes = ofdm_acq_fold_bytes(o);
#endif
    meta->n_wins = n_wins;

    free(chunk);
    freedv_close(f);
    return recs;
}

/* Feed each 32-bit field least-significant byte first via shifts so the
 * digest is independent of host endianness and struct padding. */
static uint64_t golden_hash(const win_rec_t *recs, unsigned n)
{
    uint64_t h = 14695981039346656037ULL;
    for (unsigned w = 0; w < n; w++) {
        uint32_t fields[4] = {
            recs[w].mx_bits,
            recs[w].foff_bits,
            (uint32_t)recs[w].ct_est,
            (uint32_t)recs[w].timing_valid
        };
        for (int f = 0; f < 4; f++) {
            uint32_t v = fields[f];
            for (int b = 0; b < 4; b++) {
                h ^= (uint64_t)((v >> (8 * b)) & 0xffu);
                h *= 1099511628211ULL;
            }
        }
    }
    return h;
}

static void print_golden_table(unsigned n_modes, const mode_case_t *cases,
                               const unsigned *win_counts,
                               win_rec_t *const *off_recs)
{
    for (unsigned m = 0; m < n_modes; m++) {
        uint64_t h = golden_hash(off_recs[m], win_counts[m]);
        printf("    { %4u, 0x%016llxULL },  /* %s */\n",
               win_counts[m], (unsigned long long)h, cases[m].name);
    }
}

/* Computed from the window records of the unmodified library, which the
 * switch-off path must reproduce bit for bit.  Valid only under the platform
 * guard in verify_off_against_golden below (different FP rounding elsewhere). */
static const struct { unsigned n_wins; uint64_t hash; } acq_fold_golden[] = {
    { 3243, 0x617894b4f1cc3d65ULL },  /* DATAC16 */
    { 2465, 0x29fb5ce0866bfa9fULL },  /* DATAC15 */
    {  572, 0xf9d487ae8c4279edULL },  /* DATAC4 */
    {  308, 0x40c4d5c5073dc8b9ULL },  /* DATAC1 */
    {  245, 0x579c02d9d84593d4ULL },  /* DATAC3 */
    {  189, 0x14f9f468da757259ULL },  /* DATAC17 */
    {  110, 0xb5bbdaf76c55bf8bULL },  /* QAM16C2 */
    {   69, 0xd3a66f56b2ef151bULL },  /* DATAC16_FSTEP7 */
};

static void verify_off_against_golden(const mode_case_t *cases, unsigned n_modes,
                                      short *const *audios,
                                      const int *audio_lens,
                                      const unsigned *win_counts,
                                      win_rec_t *const *off_recs,
                                      unsigned total_windows)
{
#if defined(__x86_64__) && !defined(__FMA__) && !defined(__FAST_MATH__) && defined(__SSE2_MATH__)
    (void)audios;
    (void)audio_lens;
    TEST_ASSERT_EQUAL_UINT(
        (unsigned)(sizeof(acq_fold_golden) / sizeof(acq_fold_golden[0])),
        n_modes);

    unsigned checked = 0;
    for (unsigned m = 0; m < n_modes; m++) {
        if (win_counts[m] != acq_fold_golden[m].n_wins) {
            printf("golden window count mismatch for %s: expected %u, got %u\n",
                   cases[m].name, acq_fold_golden[m].n_wins, win_counts[m]);
            TEST_FAIL_MESSAGE("off run window count differs from acq_fold_golden");
        }
        uint64_t h = golden_hash(off_recs[m], win_counts[m]);
        if (h != acq_fold_golden[m].hash) {
            printf("golden hash mismatch for %s: expected 0x%016llx, got 0x%016llx\n",
                   cases[m].name,
                   (unsigned long long)acq_fold_golden[m].hash,
                   (unsigned long long)h);
            TEST_FAIL_MESSAGE("off run hash differs from acq_fold_golden");
        }
        checked += win_counts[m];
    }
    TEST_ASSERT_EQUAL_UINT(total_windows, checked);
    printf("(1) golden comparison (switch off): %u/%u windows bitwise identical\n",
           checked, total_windows);
#else
    /* Builds without x86-64 SSE2 semantics, or with FMA / fast-math enabled,
     * round differently from the build that recorded acq_fold_golden[]. */
#if !defined(__x86_64__)
    const char *skip_reason = "not x86_64";
#elif defined(__FMA__)
    const char *skip_reason =
        "built with fused multiply-add (__FMA__): the table was recorded without it";
#elif defined(__FAST_MATH__)
    const char *skip_reason = "built with fast-math (__FAST_MATH__)";
#elif !defined(__SSE2_MATH__)
    const char *skip_reason =
        "not built with SSE arithmetic (x87 excess precision)";
#endif
    printf("SKIP golden comparison: %s\n", skip_reason);
    unsigned checked = 0;
    for (unsigned m = 0; m < n_modes; m++) {
        run_meta_t meta2;
        win_rec_t *off2 = run_window_stream(&cases[m], false, audios[m],
                                            audio_lens[m], &meta2, NULL);
        TEST_ASSERT_EQUAL_UINT(win_counts[m], meta2.n_wins);
        TEST_ASSERT_EQUAL_INT(
            0, memcmp(off_recs[m], off2, sizeof(win_rec_t) * win_counts[m]));
        checked += meta2.n_wins;
        free(off2);
    }
    TEST_ASSERT_EQUAL_UINT(total_windows, checked);
    printf("(1) two off runs comparison: %u/%u windows bitwise identical\n",
           checked, total_windows);
#endif
}

static void test_acq_fold_windows(void)
{
    static const mode_case_t cases[] = {
        { "DATAC16",          FREEDV_MODE_DATAC16, 0.0f, 18, 100, true  },
        { "DATAC15",          FREEDV_MODE_DATAC15, 0.0f, 14,  64, true  },
        { "DATAC4",           FREEDV_MODE_DATAC4,  0.0f,  3,  11, true  },
        { "DATAC1",           FREEDV_MODE_DATAC1,  0.0f,  3,   7, false },
        { "DATAC3",           FREEDV_MODE_DATAC3,  0.0f,  3,   7, false },
        { "DATAC17",          FREEDV_MODE_DATAC17, 0.0f,  2,   5, false },
        { "QAM16C2",          FREEDV_MODE_QAM16C2, 0.0f,  2,   5, false },
        { "DATAC16_FSTEP7",   FREEDV_MODE_DATAC16, 7.0f,  1,   2, false }
    };
    enum { N_CASES = (int)(sizeof(cases) / sizeof(cases[0])) };

    short *audios[N_CASES];
    int audio_lens[N_CASES];
    win_rec_t *off_recs[N_CASES];
    run_meta_t off_meta[N_CASES];
    unsigned win_counts[N_CASES];
    unsigned total_windows = 0;

    for (int m = 0; m < N_CASES; m++) {
        uint64_t seed = 0xAC0F01D0ULL + (uint64_t)m * 10007ULL;
        audios[m] = build_mode_stream(&cases[m], seed, &audio_lens[m]);
        off_recs[m] = run_window_stream(&cases[m], false, audios[m],
                                        audio_lens[m], &off_meta[m], NULL);
        win_counts[m] = off_meta[m].n_wins;
        total_windows += win_counts[m];
        TEST_ASSERT_EQUAL_UINT(0, (unsigned)off_meta[m].fold_used);
    }

    TEST_ASSERT_TRUE_MESSAGE(total_windows >= 5000,
                             "expected at least 5000 evaluated windows");

    const char *gw = getenv("ACQ_FOLD_GOLDEN_WRITE");
    if (gw != NULL && gw[0] != '\0') {
        print_golden_table((unsigned)N_CASES, cases, win_counts, off_recs);
        for (int m = 0; m < N_CASES; m++) {
            free(off_recs[m]);
            free(audios[m]);
        }
        return;
    }

    verify_off_against_golden(cases, (unsigned)N_CASES, audios, audio_lens,
                              win_counts, off_recs, total_windows);

#ifndef ACQ_FOLD_REFERENCE_BUILD
    unsigned total_diff_wins = 0;
    unsigned total_near_tie_wins = 0;
    unsigned total_other_diff_wins = 0;
    unsigned total_coarse_checked = 0;
    unsigned total_coarse_diff_tf = 0;
    unsigned total_coarse_non_tie = 0;
    double global_coarse_max_rel = 0.0;
    int datac16_nfft = 0;
    bool datac16_folded = false;
    int stock_differing_precond = 0;

    printf("(2) switch on vs off per mode:\n");
    for (int m = 0; m < N_CASES; m++) {
        run_meta_t on_meta;
        win_rec_t *on_recs = run_window_stream(&cases[m], true, audios[m],
                                               audio_lens[m], &on_meta,
                                               off_recs[m]);

        TEST_ASSERT_EQUAL_UINT(win_counts[m], on_meta.n_wins);

        bool took_fold = (on_meta.fold_used > 0);
        if (m == 0) {
            datac16_nfft = on_meta.nfft;
            datac16_folded = took_fold;
        } else if (cases[m].fstep_override == 0.0f) {
            if (on_meta.nfft != datac16_nfft || took_fold != datac16_folded)
                stock_differing_precond++;
        }

        total_diff_wins += on_meta.diff_wins;
        total_near_tie_wins += on_meta.near_tie_wins;
        total_other_diff_wins += on_meta.other_diff_wins;
        total_coarse_checked += on_meta.coarse_wins_checked;
        total_coarse_diff_tf += on_meta.coarse_diff_tf;
        total_coarse_non_tie += on_meta.coarse_non_tie_diff;
        if (on_meta.coarse_max_rel_mx > global_coarse_max_rel)
            global_coarse_max_rel = on_meta.coarse_max_rel_mx;

        printf("  mode=%-15s nfft=%4d fold_used=%4lu (%s) fold_bytes=%6zu "
               "windows=%4u diff_wins=%u near_tie_wins=%u other_diff_wins=%u "
               "coarse_chk=%3u coarse_diff_tf=%u coarse_max_rel_mx=%.3e\n",
               cases[m].name, on_meta.nfft, on_meta.fold_used,
               took_fold ? "yes" : "no", on_meta.fold_bytes,
               win_counts[m], on_meta.diff_wins, on_meta.near_tie_wins,
               on_meta.other_diff_wins,
               on_meta.coarse_wins_checked, on_meta.coarse_diff_tf,
               on_meta.coarse_max_rel_mx);

        TEST_ASSERT_EQUAL_UINT_MESSAGE(
            0, on_meta.other_diff_wins,
            "window record differed from off without a < 1e-5 coarse near tie");

        if (took_fold) {
            TEST_ASSERT_TRUE(on_meta.coarse_wins_checked > 0);
            TEST_ASSERT_EQUAL_UINT_MESSAGE(
                0, on_meta.coarse_non_tie_diff,
                "non-tie coarse (t,f) difference vs double reference");
            TEST_ASSERT_TRUE_MESSAGE(
                on_meta.coarse_max_rel_mx <= 1e-4,
                "coarse timing_mx relative error vs double reference > 1e-4");
        }

        if (cases[m].must_fold) {
            TEST_ASSERT_TRUE_MESSAGE(on_meta.fold_used > 0,
                                     "expected folded path to be used");
            TEST_ASSERT_EQUAL_UINT(win_counts[m], (unsigned)on_meta.fold_used);
            TEST_ASSERT_TRUE(on_meta.fold_bytes > 0);
        }
        if (!took_fold) {
            TEST_ASSERT_EQUAL_UINT(0, (unsigned)on_meta.fold_used);
            TEST_ASSERT_EQUAL_INT_MESSAGE(
                0,
                memcmp(off_recs[m], on_recs, sizeof(win_rec_t) * win_counts[m]),
                "fallback mode must be bitwise identical off vs on");
        }

        free(on_recs);
    }

    if (stock_differing_precond > 0) {
        printf("  stock mode precondition check: %d stock mode(s) differed from "
               "DATAC16 in nfft or fold path usage\n", stock_differing_precond);
    } else {
        printf("  stock mode precondition check: every stock mode tested took "
               "the fold path with the same nfft (%d) as DATAC16; fallback "
               "verified via DATAC16_FSTEP7\n", datac16_nfft);
    }

    printf("(2) TOTAL: windows=%u diff_wins=%u near_tie_wins=%u "
           "other_diff_wins=%u coarse_chk=%u coarse_diff_tf=%u "
           "coarse_non_tie=%u coarse_max_rel_mx=%.3e\n",
           total_windows, total_diff_wins, total_near_tie_wins,
           total_other_diff_wins, total_coarse_checked, total_coarse_diff_tf,
           total_coarse_non_tie, global_coarse_max_rel);

    TEST_ASSERT_EQUAL_UINT(0, total_other_diff_wins);
    /* A paired run of the fold against the stock search over 1,010,642 windows
     * in nine cases (DATAC16 twice, DATAC15, DATAC1, DATAC17, DATAC4, DATAC3,
     * QAM16C2, DATAC13; noise and bursts) found one differing window, so more
     * than 3 accepted near ties in the 7201 windows of this test is a defect,
     * not chance; without a bound the acceptance rule, which looks only at the
     * coarse pick, would hide a fault after the coarse stage. */
    TEST_ASSERT_TRUE_MESSAGE(
        total_near_tie_wins <= 3,
        "more accepted near ties than chance allows: a defect after the coarse stage?");
    TEST_ASSERT_TRUE(total_coarse_checked > 0);
    TEST_ASSERT_EQUAL_UINT(0, total_coarse_non_tie);
    TEST_ASSERT_TRUE(global_coarse_max_rel <= 1e-4);
#endif /* !ACQ_FOLD_REFERENCE_BUILD */

    for (int m = 0; m < N_CASES; m++) {
        free(off_recs[m]);
        free(audios[m]);
    }
}

#ifndef ACQ_FOLD_REFERENCE_BUILD
typedef struct {
    int status;
    int nin_after;
    int nb;
    size_t pay_off;
    size_t pay_len;
} rx_call_rec_t;

typedef struct {
    rx_call_rec_t *calls;
    size_t n_calls;
    unsigned char *pay_blob;
    size_t pay_blob_len;
    unsigned syncs;
    unsigned delivered;
    unsigned payload_verified;
} e2e_trace_t;

static void run_e2e_receiver(int mode, bool fold_en, const short *audio,
                             int total_samples, int n_bursts,
                             const unsigned char *sent_payloads, int nbytes,
                             e2e_trace_t *tr)
{
    memset(tr, 0, sizeof(*tr));
    struct freedv *rx = freedv_open(mode);
    TEST_ASSERT_NOT_NULL(rx);
    freedv_set_frames_per_burst(rx, 1);
    ofdm_set_acq_fold_enable(rx->ofdm, fold_en);
    freedv_set_sync(rx, FREEDV_SYNC_UNSYNC);

    int max_nin = freedv_get_n_max_modem_samples(rx) + 64;
    short *chunk = (short *)malloc(sizeof(short) * (size_t)max_nin);
    unsigned char *out = (unsigned char *)malloc((size_t)nbytes + 16);
    TEST_ASSERT_NOT_NULL(chunk);
    TEST_ASSERT_NOT_NULL(out);

    size_t call_cap = 1024;
    size_t blob_cap = (size_t)(n_bursts + 4) * (size_t)nbytes;
    tr->calls = (rx_call_rec_t *)malloc(sizeof(rx_call_rec_t) * call_cap);
    tr->pay_blob = (unsigned char *)malloc(blob_cap > 0 ? blob_cap : 64);
    TEST_ASSERT_NOT_NULL(tr->calls);
    TEST_ASSERT_NOT_NULL(tr->pay_blob);

    int pos = 0;
    bool prev_sync = false;
    while (pos < total_samples) {
        int nin = freedv_nin(rx);
        TEST_ASSERT_TRUE(nin >= 0 && nin <= max_nin);
        for (int i = 0; i < nin; i++)
            chunk[i] = (pos + i < total_samples) ? audio[pos + i] : 0;
        pos += nin;

        int nb = (int)freedv_rawdatarx(rx, out, chunk);
        int st = freedv_get_rx_status(rx);
        int nin_after = freedv_nin(rx);

        bool now_sync = (st & FREEDV_RX_SYNC) != 0;
        if (now_sync && !prev_sync) tr->syncs++;
        prev_sync = now_sync;

        size_t pay_off = 0, pay_len = 0;
        if (nb > 0 && !(st & FREEDV_RX_BIT_ERRORS)) {
            tr->delivered++;
            pay_off = tr->pay_blob_len;
            pay_len = (size_t)nb;
            if (pay_off + pay_len > blob_cap) {
                blob_cap = (pay_off + pay_len) * 2;
                tr->pay_blob = (unsigned char *)realloc(tr->pay_blob, blob_cap);
                TEST_ASSERT_NOT_NULL(tr->pay_blob);
            }
            memcpy(tr->pay_blob + pay_off, out, pay_len);
            tr->pay_blob_len += pay_len;

            for (int b = 0; b < n_bursts; b++) {
                if (nb >= nbytes - 2 &&
                    memcmp(out, sent_payloads + (size_t)b * (size_t)nbytes,
                           (size_t)(nbytes - 2)) == 0) {
                    tr->payload_verified++;
                    break;
                }
            }
        }

        if (tr->n_calls == call_cap) {
            call_cap *= 2;
            tr->calls = (rx_call_rec_t *)realloc(
                tr->calls, sizeof(rx_call_rec_t) * call_cap);
            TEST_ASSERT_NOT_NULL(tr->calls);
        }
        tr->calls[tr->n_calls].status    = st;
        tr->calls[tr->n_calls].nin_after = nin_after;
        tr->calls[tr->n_calls].nb        = nb;
        tr->calls[tr->n_calls].pay_off   = pay_off;
        tr->calls[tr->n_calls].pay_len   = pay_len;
        tr->n_calls++;

        if (nin == 0 && nin_after == 0) {
            /* Guard against pathological zero-advance loops if pos == total. */
            if (pos >= total_samples) break;
        }
    }

    if (fold_en)
        TEST_ASSERT_TRUE(rx->ofdm->acq_fold_used > 0);
    else
        TEST_ASSERT_EQUAL_UINT(0, (unsigned)rx->ofdm->acq_fold_used);

    free(out);
    free(chunk);
    freedv_close(rx);
}

static void free_e2e_trace(e2e_trace_t *tr)
{
    free(tr->calls);
    free(tr->pay_blob);
    memset(tr, 0, sizeof(*tr));
}

static void run_e2e_mode(const char *name, int mode, int n_bursts, uint64_t seed)
{
    const double snrs_db[7] = { -12.0, -9.0, -6.0, -3.0, 0.0, 4.0, 10.0 };
    const double foffs_hz[9] = {
        -50.0, -35.0, -17.3, -2.5, 0.0, 3.7, 22.5, 47.3, 55.0
    };

    struct freedv *tx = freedv_open(mode);
    TEST_ASSERT_NOT_NULL(tx);
    freedv_set_frames_per_burst(tx, 1);

    int spf    = ofdm_get_samples_per_frame(tx->ofdm);
    int nbytes = freedv_get_bits_per_modem_frame(tx) / 8;
    int ntx    = freedv_get_n_tx_modem_samples(tx);
    int npre   = freedv_get_n_tx_preamble_modem_samples(tx);
    int npost  = freedv_get_n_tx_postamble_modem_samples(tx);

    size_t cap = (size_t)n_bursts * (size_t)(npre + ntx + npost + 4 * spf + 32)
               + (size_t)(6 * spf);
    short *audio = (short *)malloc(sizeof(short) * cap);
    unsigned char *sent =
        (unsigned char *)malloc((size_t)n_bursts * (size_t)nbytes);
    TEST_ASSERT_NOT_NULL(audio);
    TEST_ASSERT_NOT_NULL(sent);

    uint64_t rng = seed;
    size_t pos = 0;
    double last_sigma = 300.0;
    for (int b = 0; b < n_bursts; b++) {
        double snr  = snrs_db[b % 7];
        double foff = foffs_hz[(b * 5 + b / 7) % 9];
        double *clean = NULL;
        double sigma = 0.0;
        int blen = make_clean_shifted_burst(
            tx, snr, foff, false, &rng, &clean,
            sent + (size_t)b * (size_t)nbytes, &sigma);
        last_sigma = sigma;

        int gap = 2 * spf + ((b * 173) % (2 * spf)) + (b & 3);
        TEST_ASSERT_TRUE(pos + (size_t)gap + (size_t)blen < cap);
        for (int i = 0; i < gap; i++)
            audio[pos++] = clamp_s16(sigma * gauss(&rng));
        for (int i = 0; i < blen; i++)
            audio[pos++] = clamp_s16(clean[i] + sigma * gauss(&rng));
        free(clean);
    }

    int tail = 4 * spf;
    TEST_ASSERT_TRUE(pos + (size_t)tail <= cap);
    for (int i = 0; i < tail; i++)
        audio[pos++] = clamp_s16(last_sigma * gauss(&rng));
    freedv_close(tx);

    e2e_trace_t tr_off, tr_on;
    run_e2e_receiver(mode, false, audio, (int)pos, n_bursts, sent, nbytes,
                     &tr_off);
    run_e2e_receiver(mode, true,  audio, (int)pos, n_bursts, sent, nbytes,
                     &tr_on);

    printf("  e2e %-8s bursts=%d off=(calls=%zu syncs=%u delivered=%u verified=%u) "
           "on=(calls=%zu syncs=%u delivered=%u verified=%u)\n",
           name, n_bursts,
           tr_off.n_calls, tr_off.syncs, tr_off.delivered, tr_off.payload_verified,
           tr_on.n_calls,  tr_on.syncs,  tr_on.delivered,  tr_on.payload_verified);

    size_t min_calls = tr_off.n_calls < tr_on.n_calls ? tr_off.n_calls
                                                      : tr_on.n_calls;
    for (size_t c = 0; c < min_calls; c++) {
        const rx_call_rec_t *a = &tr_off.calls[c];
        const rx_call_rec_t *b = &tr_on.calls[c];
        bool same = (a->status == b->status) &&
                    (a->nin_after == b->nin_after) &&
                    (a->nb == b->nb) &&
                    (a->pay_len == b->pay_len) &&
                    (a->pay_len == 0 ||
                     memcmp(tr_off.pay_blob + a->pay_off,
                            tr_on.pay_blob + b->pay_off, a->pay_len) == 0);
        if (!same) {
            printf("  [e2e-mismatch] mode=%s first differing call=%zu "
                   "off=(status=0x%x nin=%d nb=%d pay_len=%zu) "
                   "on=(status=0x%x nin=%d nb=%d pay_len=%zu)\n",
                   name, c,
                   a->status, a->nin_after, a->nb, a->pay_len,
                   b->status, b->nin_after, b->nb, b->pay_len);
            free_e2e_trace(&tr_off);
            free_e2e_trace(&tr_on);
            free(sent);
            free(audio);
            TEST_FAIL_MESSAGE("end-to-end freedv_rawdatarx call sequence differed");
        }
    }

    if (tr_off.n_calls != tr_on.n_calls) {
        printf("  [e2e-mismatch] mode=%s call count differed at %zu: "
               "off=%zu on=%zu\n",
               name, min_calls, tr_off.n_calls, tr_on.n_calls);
        free_e2e_trace(&tr_off);
        free_e2e_trace(&tr_on);
        free(sent);
        free(audio);
        TEST_FAIL_MESSAGE("end-to-end freedv_rawdatarx call count differed");
    }

    TEST_ASSERT_TRUE(tr_off.delivered > 0);
    TEST_ASSERT_EQUAL_UINT(tr_off.delivered, tr_off.payload_verified);

    free_e2e_trace(&tr_off);
    free_e2e_trace(&tr_on);
    free(sent);
    free(audio);
}

static void test_acq_fold_e2e(void)
{
    printf("(3) end-to-end freedv_rawdatarx stream comparison:\n");
    run_e2e_mode("DATAC16", FREEDV_MODE_DATAC16, 14, 0xE2E00016ULL);
    run_e2e_mode("DATAC15", FREEDV_MODE_DATAC15, 14, 0xE2E00015ULL);
    run_e2e_mode("DATAC1",  FREEDV_MODE_DATAC1,  10, 0xE2E00001ULL);
}
#endif /* !ACQ_FOLD_REFERENCE_BUILD */

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_acq_fold_windows);
#ifndef ACQ_FOLD_REFERENCE_BUILD
    {
        const char *gw = getenv("ACQ_FOLD_GOLDEN_WRITE");
        if (gw == NULL || gw[0] == '\0')
            RUN_TEST(test_acq_fold_e2e);
    }
#endif
    return UNITY_END();
}
