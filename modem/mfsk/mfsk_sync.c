/* MFSK preamble acquisition — pure-C port of v1 cl_ofdm::time_sync_mfsk_corr.
 *
 * Copyright (C) 2022-2024 Fadi Jerji (original C++ implementation)
 * Copyright (C) 2026 Rhizomatica (C port)
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "mfsk_sync.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* Acceptance threshold for the normalised preamble correlation.
 *
 * The per-symbol statistic is |corr|^2/(E_tmpl * E_rx) = SNR_sym/(1+SNR_sym),
 * so a threshold T only admits SNR_sym >= T/(1-T).  The original 0.5 therefore
 * demanded SNR_sym >= 0 dB, and THAT was the fringe floor of the entire MFSK
 * mode -- not the code.  Sweeping all five LDPC rates (1/2 down to 1/16) gave
 * byte-identical FER curves, because below 0 dB nothing ever reached the
 * decoder.
 *
 * Measured on AWGN over the real two-burst (~104k sample) window with the
 * 4-symbol preamble:
 *
 *     noise-only max metric    0.037 - 0.049   (flat vs SNR -- it is normalised)
 *     signal @ SNR3k  -5.1 dB  0.219
 *     signal @ SNR3k  -9.1 dB  0.091
 *
 * 0.08 sits ~1.6x above the measured noise maximum (0 false syncs in 600
 * noise-only searches) and moves the 50% FER point from -0.6 dB to about
 * -11.4 dB SNR3k.  Below roughly -12 dB the signal metric reaches the noise
 * floor itself, which no threshold can recover: that needs a detector which
 * COMBINES the preamble symbols rather than averaging per-symbol normalised
 * ratios, since averaging gains nothing from preamble length.
 *
 * Overridable at build time (-DMFSK_SYNC_ACCEPT=...) for sweeps. */
#ifndef MFSK_SYNC_ACCEPT
#define MFSK_SYNC_ACCEPT 0.08
#endif

/* Refined timing only, when the receiver can verify a whole frame. */
#ifndef MFSK_SYNC_FRAME_ACCEPT
#define MFSK_SYNC_FRAME_ACCEPT 0.06
#endif

/* Per-symbol floor, applied as an AND across the preamble: one symbol below it
 * discards the whole candidate.  It must stay well under the accept threshold,
 * because at the fringe individual symbols scatter around the mean and a floor
 * close to the threshold throws away genuine preambles for a single weak
 * symbol.  (The old 0.05 was 62% of the old 0.5 gate.) */
#ifndef MFSK_SYNC_SYM_FLOOR
#define MFSK_SYNC_SYM_FLOOR (MFSK_SYNC_ACCEPT / 3.0)
#endif

/* Fine timing tries every sample within a symbol of a coarse peak.
 * For a single tone each adjacent dot product only needs the samples
 * leaving and entering the window. Screen out clear misses in small
 * blocks. Always score possible winners directly, in the original order. */
enum { FINE_LOOKS = 256 };

static inline double norm2(double complex z)
{
    return creal(z) * creal(z) + cimag(z) * cimag(z);
}

static double fine_screen(const double complex *rx, const double complex *tmpl,
                          const double *energy, int symbols, int n, int looks, double *score)
{
    if (n < 2 || n > 640 || looks < 8) return 0;
    memset(score, 0, (size_t)looks * sizeof(*score));
    for (int k = 0; k < symbols; k++, tmpl += n, rx += n)
    {
        if (cabs(tmpl[0]) < 1e-12 || cabs(tmpl[1]) < 1e-12) return 0;
        double complex rot = tmpl[1] / tmpl[0];
        rot /= cabs(rot);
        double complex t = tmpl[0], dot = 0;
        double e = 0, err = 0;
        for (int j = 0; j < n; j++)
        {
            err += norm2(t - tmpl[j]);
            dot += t * conj(rx[j]);
            e += norm2(rx[j]);
            t *= rot;
        }
        /* Reject non-tones, including a template with several streams. */
        if (!(err <= energy[k] * 1e-20)) return 0;
        double seen = e;
        for (int j = 0; j < looks; j++)
        {
            if (j)
            {
                double complex x = rx[j - 1], y = rx[j - 1 + n];
                /* t is the tone at n. Shift the surviving terms back one. */
                dot = (dot - tmpl[0] * conj(x) + t * conj(y)) * conj(rot);
                seen += norm2(y);
                e += norm2(y) - norm2(x);
            }
            /* A quiet window after a loud one can lose precision; an
             * erased symbol changes the divisor. Score either directly. */
            if (e < seen * 1e-3 || e * energy[k] < 1e-26) score[j] = -1;
            else if (score[j] >= 0) score[j] += norm2(dot) / (energy[k] * e);
        }
    }
    double top = 0;
    for (int j = 0; j < looks; j++)
        if (score[j] > top) top = score[j];
    /* Leave room for template error (relative norm <= 1e-10), sliding
     * roundoff and near ties. A nonpositive cutoff disables the screen. */
    return top - 1e-6 * symbols;
}

static int build_tmpl(const mfsk_t *m, const ofdm_frame_t *o, int postamble,
                      double complex *tmpl_out, double *sym_energy_out)
{
    int Nofdm = ofdm_frame_nofdm(o);
    int P = postamble ? m->postamble_nSymb : m->preamble_nSymb;

    /* known tone bins (frequency domain), P symbols x Nc */
    mfsk_cplx pbins[8 * 512];         /* P<=8, Nc<=512 */
    if (postamble) mfsk_generate_postamble(m, pbins, P);
    else           mfsk_generate_preamble(m, pbins, P);

    for (int s = 0; s < P; s++)
    {
        double complex bins[512], pad[1024], t[1024], cp[1088];
        for (int k = 0; k < o->Nc; k++)
            bins[k] = pbins[s * m->Nc + k].re + pbins[s * m->Nc + k].im * I;
        ofdm_zero_padder(o, bins, pad);
        ofdm_ifft(o, pad, t);
        ofdm_gi_adder(o, t, cp);       /* Nofdm time samples */
        double e = 0.0;
        for (int n = 0; n < Nofdm; n++)
        {
            tmpl_out[s * Nofdm + n] = cp[n];
            e += creal(cp[n] * conj(cp[n]));
        }
        sym_energy_out[s] = e;
    }
    return P;
}

int mfsk_sync_build_template(const mfsk_t *m, const ofdm_frame_t *o,
                             double complex *tmpl_out, double *sym_energy_out)
{
    return build_tmpl(m, o, 0, tmpl_out, sym_energy_out);
}

int mfsk_sync_build_postamble_template(const mfsk_t *m, const ofdm_frame_t *o,
                                       double complex *tmpl_out,
                                       double *sym_energy_out)
{
    return build_tmpl(m, o, 1, tmpl_out, sym_energy_out);
}

/* Consecutive coarse looks overlap by three quarters of a symbol. For
 * a tone the four quarters of its template only differ by a rotation,
 * so a look needs just one new quarter dot product. Use this only to
 * reject a clear miss on symbol zero: the normal search still scores
 * every possible hit in the original order. */
typedef struct {
    double complex rot[4], dot[4];
    double energy[4];
} first_symbol_t;

static bool first_symbol_init(first_symbol_t *s, const double complex *t, int step, double energy)
{
    if (cabs(t[0]) < 1e-12) return false;
    s->rot[0] = 1.0;
    double residual = 0.0;
    for (int k = 1; k < 4; k++)
    {
        s->rot[k] = t[k * step] / t[0];
        for (int i = 0; i < step; i++)
        {
            double complex e = t[k * step + i] - s->rot[k] * t[i];
            residual += creal(e) * creal(e) + cimag(e) * cimag(e);
        }
    }
    return residual <= energy * 1e-20;
}

static bool first_symbol_miss(first_symbol_t *s, const double complex *t,
                              const double complex *r, int step, int look,
                              double energy, double min_score)
{
    for (int k = look ? 3 : 0; k < 4; k++)
    {
        double re = 0, im = 0, e = 0;
        for (int i = 0; i < step; i++)
        {
            double x = creal(r[k * step + i]), y = cimag(r[k * step + i]);
            re += creal(t[i]) * x + cimag(t[i]) * y;
            im += cimag(t[i]) * x - creal(t[i]) * y;
            e += x * x + y * y;
        }
        s->dot[(look + k) % 4] = re + I * im;
        s->energy[(look + k) % 4] = e;
    }
    double complex z = 0;
    double sum = 0;
    for (int k = 0; k < 4; k++)
    {
        z += s->rot[k] * s->dot[(look + k) % 4];
        sum += s->energy[(look + k) % 4];
    }
    /* A zero-filled symbol is skipped, not rejected. Leave room for
     * the template residual and roundoff near either decision. */
    double d = energy * sum;
    return d > 1e-29 && creal(z) * creal(z) + cimag(z) * cimag(z) < (min_score - 1e-8) * d;
}

int mfsk_sync_frame(const double complex *rx, int rx_len, int interp,
                    const double complex *tmpl, const double *sym_energy,
                    int template_nsymb, int Nofdm, int search_start_symb,
                    bool try_weak, double *out_metric)
{
    int sym_period = Nofdm * interp;
    int buffer_nsymb = rx_len / sym_period;

    int p1_start = (search_start_symb > 0) ? search_start_symb * sym_period : 0;
    int p1_end = (buffer_nsymb - template_nsymb) * sym_period;

    const double accept_thresh = MFSK_SYNC_ACCEPT;
    const double floor_thresh  = MFSK_SYNC_SYM_FLOOR;

    enum { P1_OVERSAMPLE = 4, P1_TOP_K = 8 };
    int p1_step = sym_period / P1_OVERSAMPLE;
    if (p1_step < 1) p1_step = 1;

    struct { int pos; double metric; } cand[P1_TOP_K];
    int n_cand = 0;
    double best_p1 = -1.0; int best_p1_pos = -1;
    const double per_sym_floor = floor_thresh;
    first_symbol_t first;
    bool reuse = interp == 1 && Nofdm == 4 * p1_step && template_nsymb > 0 &&
                 p1_end - p1_start >= 2 * sym_period &&
                 first_symbol_init(&first, tmpl, p1_step, sym_energy[0]);

    for (int base = p1_start, look = 0; base <= p1_end; base += p1_step, look++)
    {
        if (base + (template_nsymb * Nofdm - 1) * interp >= rx_len) break;
        if (reuse && first_symbol_miss(&first, tmpl, rx + base, p1_step, look,
                                       sym_energy[0], per_sym_floor)) continue;

        double total = 0.0; int valid = 0; int rejected = 0;
        for (int k = 0; k < template_nsymb && !rejected; k++)
        {
            int toff = k * Nofdm;
            int roff = base + k * sym_period;
            double cr = 0.0, cim = 0.0, erx = 0.0;
            for (int n = 0; n < Nofdm; n++)
            {
                double complex r = rx[roff + n * interp];
                double t_re = creal(tmpl[toff + n]), t_im = cimag(tmpl[toff + n]);
                double r_re = creal(r), r_im = cimag(r);
                cr  += t_re * r_re + t_im * r_im;
                cim += t_im * r_re - t_re * r_im;
                erx += r_re * r_re + r_im * r_im;
            }
            double denom = sym_energy[k] * erx;
            if (denom > 1e-30)
            {
                double sm = (cr * cr + cim * cim) / denom;
                if (sm < per_sym_floor) { rejected = 1; break; }
                total += sm; valid++;
            }
        }
        /* No symbol with energy: nothing here to correlate.  Exact digital
         * zeros (a muted input) made every position such a candidate at
         * metric 0, filling the top-K, and the refinement below then ran on
         * all of them, every look and every hypothesis: a whole core per
         * listener (#451).  A position with any symbol of energy is searched
         * as before, so a dropout that zero-fills part of a preamble (RTP and
         * HL2 fill lost packets with zeros) is still found on the rest. */
        if (rejected || valid == 0) continue;
        double metric = total / valid;

        /* insert into descending top-K */
        if (n_cand < P1_TOP_K || metric > cand[n_cand - 1].metric)
        {
            int at = (n_cand < P1_TOP_K) ? n_cand : P1_TOP_K - 1;
            for (int t = 0; t < n_cand && t < P1_TOP_K; t++)
                if (metric > cand[t].metric) { at = t; break; }
            int end = (n_cand < P1_TOP_K) ? n_cand : P1_TOP_K - 1;
            for (int u = end; u > at; u--) cand[u] = cand[u - 1];
            cand[at].pos = base; cand[at].metric = metric;
            if (n_cand < P1_TOP_K) n_cand++;
        }
        if (metric > best_p1) { best_p1 = metric; best_p1_pos = base; }
        if (metric > accept_thresh) break;  /* earliest strong preamble */
    }

    if (best_p1_pos < 0) { if (out_metric) *out_metric = best_p1; return -1; }

    /* Phase 2: fine refinement on all top-K candidates */
    int search_half = sym_period;
    int best_fine = best_p1_pos; double best_fine_metric = -1.0;

    for (int c = 0; c < n_cand; c++)
    {
        int coarse = cand[c].pos;
        double score[FINE_LOOKS], cutoff = 0;
        int first = 0, last = -1;
        for (int d = coarse - search_half; d <= coarse + search_half; d += interp)
        {
            if (d < 0) continue;
            if (interp == 1 && d > last)
            {
                first = d;
                last = rx_len - template_nsymb * Nofdm;
                if (last < d) break;
                if (last > coarse + search_half) last = coarse + search_half;
                if (last >= d + FINE_LOOKS) last = d + FINE_LOOKS - 1;
                cutoff = fine_screen(rx + d, tmpl, sym_energy, template_nsymb,
                                     Nofdm, last - first + 1, score);
            }
            if (cutoff > 0 && score[d - first] >= 0 && score[d - first] < cutoff) continue;
            double total = 0.0; int valid = 0, oob = 0;
            for (int k = 0; k < template_nsymb && !oob; k++)
            {
                int toff = k * Nofdm;
                int rbase = d + k * sym_period;
                if (rbase + (Nofdm - 1) * interp >= rx_len) { oob = 1; break; }
                double cr = 0.0, cim = 0.0, erx = 0.0;
                for (int n = 0; n < Nofdm; n++)
                {
                    double complex r = rx[rbase + n * interp];
                    double t_re = creal(tmpl[toff + n]), t_im = cimag(tmpl[toff + n]);
                    cr  += t_re * creal(r) + t_im * cimag(r);
                    cim += t_im * creal(r) - t_re * cimag(r);
                    erx += creal(r) * creal(r) + cimag(r) * cimag(r);
                }
                double denom = sym_energy[k] * erx;
                if (denom > 1e-30) { total += (cr*cr + cim*cim) / denom; valid++; }
            }
            if (oob) continue;
            double metric = (valid > 0) ? total / valid : 0.0;
            if (metric > best_fine_metric) { best_fine_metric = metric; best_fine = d; }
        }
        if (best_fine_metric > accept_thresh) break;
    }

    if (out_metric) *out_metric = best_fine_metric;
    /* A complete payload gives us LDPC and CRC checks. Allow one more
     * timing hypothesis there, above the measured noise peaks. Do not
     * lower the per-symbol floor or stop either search on a weak peak:
     * doing so can displace a better candidate in fading. */
    const double threshold = try_weak ? fmin(accept_thresh, MFSK_SYNC_FRAME_ACCEPT) : accept_thresh;
    return (best_fine_metric < threshold) ? -1 : best_fine;
}

int mfsk_sync_search(const double complex *rx, int rx_len, int interp,
                     const double complex *tmpl, const double *sym_energy,
                     int template_nsymb, int Nofdm, int search_start_symb,
                     double *out_metric)
{
    return mfsk_sync_frame(rx, rx_len, interp, tmpl, sym_energy, template_nsymb,
                           Nofdm, search_start_symb, false, out_metric);
}

/* Pattern detection — port of v1 cl_ofdm::detect_ack_pattern (Phase 1).
 *
 * v1 slides a window and, per pattern symbol, counts it a match only when the
 * expected (hopped) tone is the PEAK bin for every stream — order-aware, so the
 * false-alarm rate is (1/M)^nStreams per symbol, not 1-(1-1/M)^nS. The decision
 * statistic is that matched-symbol count (caller compares to m->*_match_threshold);
 * E_target/E_total is a tie-break metric. Unlike v1 we depad first (same path as
 * mfsk_demod) instead of hand-mapping raw FFT bins + carrier-image mirrors, since
 * this pipeline's LPF+depad already rejects the image. */
#define MFSK_DETECT_MAX_LISTS 24

/* Two radios are never on exactly the same frequency: an IC-7100 and an sBitx
 * at 7.050 MHz, on air, were far enough apart that no pattern between them
 * was ever detected (0 of 4), while the MFSK data decoder, which searches its
 * offset, decoded the same station's frames.  Counting a symbol only when its
 * tone is the peak bin holds to +/-15 Hz, half a tone spacing; so each FFT is
 * read again shifted by whole bins, +/-MFSK_PAT_SHIFT_MAX of them (+/-78 Hz at
 * 31.25 Hz spacing), and the best shift scored.
 *
 * Whole bins leave a pattern up to half a bin between two shifts, where its
 * tone's energy splits across two bins and the peak often lands on the wrong
 * one: half a bin off cost every geometry 3-4 dB (pattern_probe; the floor's
 * 50 % point moved from -14.3 to -11.0 dB SNR3k at 15.6 Hz off, the
 * 15.625 Hz geometry's from -17.3 to -13.6 at 7.8 Hz).  So the block is also
 * read rotated down by half a bin, and the shifts step by half bins:
 * shift index si is (si - MFSK_PAT_SHIFT_MAX * 2 - 1) half bins, odd ones read
 * from the rotated FFT.  Two FFTs a position instead of one. */
#define MFSK_PAT_SHIFT_MAX 2
#define MFSK_PAT_SHIFT_HB  (2 * MFSK_PAT_SHIFT_MAX + 1)       /* +/-2.5 bins */
#define MFSK_PAT_SHIFTS    (2 * MFSK_PAT_SHIFT_HB + 1)

/* ofdm_zero_depadder, reading every bin s bins up (a signal s bins high). */
static void depad_shifted(const ofdm_frame_t *o, const double complex *in, double complex *out, int s)
{
    int Nfft = o->Nfft, Nc = o->Nc, ss = o->start_shift;
    for (int j = 0; j < Nc / 2; j++) out[j] = in[((j + Nfft - Nc / 2 + s) % Nfft + Nfft) % Nfft];
    for (int j = Nc / 2; j < Nc; j++) out[j] = in[((j - Nc / 2 + ss + s) % Nfft + Nfft) % Nfft];
}

/* The block's FFT as read and rotated down by half a bin: fftd[0] and fftd[1]. */
static void pat_ffts(const ofdm_frame_t *o, const double complex *blk, int Nofdm,
                     double complex fftd[2][2048])
{
    double complex rmv[2048], rot[2048];
    ofdm_gi_remover(o, blk, rmv);
    ofdm_fft(o, rmv, fftd[0]);
    double ph = -M_PI / (double)o->Nfft;
    double complex w = cos(ph) + I * sin(ph), r = 1.0;
    for (int n = 0; n < Nofdm; n++, r *= w) rot[n] = blk[n] * r;
    ofdm_gi_remover(o, rot, rmv);
    ofdm_fft(o, rmv, fftd[1]);
}

/* The bins at shift index si (see MFSK_PAT_SHIFTS). */
static void pat_bins(const ofdm_frame_t *o, double complex fftd[2][2048], int si, double complex *bins)
{
    int hb = si - MFSK_PAT_SHIFT_HB;                 /* half bins */
    int odd = hb & 1;
    depad_shifted(o, fftd[odd], bins, (hb - odd) / 2);
}

void mfsk_detect_patterns(const mfsk_t *m, const ofdm_frame_t *o,
                          const double complex *rx, int rx_len,
                          const int *const *tone_lists, int nlists,
                          int pattern_len, int nsymb,
                          int *scores_out, int *pos_out)
{
    if (nlists > MFSK_DETECT_MAX_LISTS) nlists = MFSK_DETECT_MAX_LISTS;

    int Nofdm = ofdm_frame_nofdm(o);
    if (rx_len < nsymb * Nofdm || nlists <= 0)
    {
        for (int l = 0; l < nlists; l++)
        {
            scores_out[l] = 0;
            if (pos_out) pos_out[l] = -1;
        }
        return;
    }

    int step = Nofdm / 8;
    if (step < 1) step = 1;
    int last_base = rx_len - nsymb * Nofdm;

    int    best_matched[MFSK_DETECT_MAX_LISTS];
    int    best_pos[MFSK_DETECT_MAX_LISTS];
    double best_metric[MFSK_DETECT_MAX_LISTS];
    for (int l = 0; l < nlists; l++)
    {
        best_matched[l] = -1; best_pos[l] = -1; best_metric[l] = -1.0;
    }

    double complex blk[2048], fftd[2][2048], bins[1024];

    for (int base = 0; base <= last_base; base += step)
    {
        int    matched[MFSK_PAT_SHIFTS][MFSK_DETECT_MAX_LISTS] = {{0}};
        double metric[MFSK_PAT_SHIFTS][MFSK_DETECT_MAX_LISTS]  = {{0.0}};

        for (int p = 0; p < nsymb; p++)
        {
            /* The costly part, and the whole reason this function exists: it
             * depends only on (base, p), never on which tones we hoped for. */
            int rbase = base + p * Nofdm;
            for (int n = 0; n < Nofdm; n++) blk[n] = rx[rbase + n];
            pat_ffts(o, blk, Nofdm, fftd);
          for (int si = 0; si < MFSK_PAT_SHIFTS; si++)
          {
            pat_bins(o, fftd, si, bins);

            double e_total = 0.0;
            for (int k = 0; k < o->Nc; k++)
            {
                double complex v = bins[k];
                e_total += creal(v) * creal(v) + cimag(v) * cimag(v);
            }

            for (int l = 0; l < nlists; l++)
            {
                int actual_tone =
                    (tone_lists[l][p % pattern_len] + p * m->tone_hop_step) % m->M;

                int    streams_matched = 0;
                double e_target = 0.0;
                for (int st = 0; st < m->nStreams; st++)
                {
                    int base_bin = m->stream_offsets[st];
                    double peak_e = -1.0; int peak_t = -1;
                    for (int t = 0; t < m->M; t++)
                    {
                        double complex v = bins[base_bin + t];
                        double e = creal(v) * creal(v) + cimag(v) * cimag(v);
                        if (e > peak_e) { peak_e = e; peak_t = t; }
                        if (t == actual_tone) e_target += e;
                    }
                    if (peak_e > 0.0 && peak_t == actual_tone) streams_matched++;
                }
                if (streams_matched == m->nStreams) matched[si][l]++;
                if (e_total > 0.0) metric[si][l] += e_target / e_total;
            }
          }
        }

        for (int si = 0; si < MFSK_PAT_SHIFTS; si++)
            for (int l = 0; l < nlists; l++)
            {
                if (matched[si][l] > best_matched[l] ||
                    (matched[si][l] == best_matched[l] && metric[si][l] > best_metric[l]))
                {
                    best_matched[l] = matched[si][l];
                    best_metric[l]  = metric[si][l];
                    best_pos[l]     = base;
                }
            }
    }

    for (int l = 0; l < nlists; l++)
    {
        scores_out[l] = (best_matched[l] < 0) ? 0 : best_matched[l];
        if (pos_out) pos_out[l] = best_pos[l];
    }
}

int mfsk_detect_pattern(const mfsk_t *m, const ofdm_frame_t *o,
                        const double complex *rx, int rx_len,
                        const int *tones, int pattern_len, int nsymb,
                        int *out_pos)
{
    /* One list of mfsk_detect_patterns, frequency search and all: the two
     * cannot drift apart. */
    const int *lists[1] = { tones };
    int score = 0, pos = -1;
    mfsk_detect_patterns(m, o, rx, rx_len, lists, 1, pattern_len, nsymb, &score, &pos);
    if (out_pos) *out_pos = pos;
    return score;
}

/* ---- streaming pattern detection ----------------------------------------- */

struct mfsk_stream_det {
    const mfsk_t       *m;
    const ofdm_frame_t *o;
    int    Nofdm, step, S;        /* S = steps per symbol */
    int    pattern_len, nsymb;
    int    ntone;                 /* nStreams * M energies per shift */
    /* baseband ring, 2 * Nofdm samples */
    double complex *bb;
    int    bb_cap;
    long long nin;                /* samples pushed since reset */
    long long npos;               /* positions (FFTs) computed */
    /* per position: e_total[shift] and energies [shift][stream*M + t] */
    int    ring;                  /* positions kept: (nsymb - 1) * S + 1 */
    double *etot;                 /* ring * SHIFTS */
    double *e;                    /* ring * SHIFTS * ntone */
    signed char *peak;            /* ring * SHIFTS * nStreams: the peak tone, -1 none */
    /* lists */
    int    tones[MFSK_STREAM_MAX_LISTS][MFSK_MAX_ACK_TONES];
    signed char expect[MFSK_STREAM_MAX_LISTS][MFSK_MAX_ACK_TONES];   /* hopped tone per symbol */
    int    thr[MFSK_STREAM_MAX_LISTS];
    /* events */
    bool   open[MFSK_STREAM_MAX_LISTS];
    int    ev_score[MFSK_STREAM_MAX_LISTS];
    double ev_metric[MFSK_STREAM_MAX_LISTS];
    long long ev_pos[MFSK_STREAM_MAX_LISTS];
    long long hold_until[MFSK_STREAM_MAX_LISTS];
    /* best since reset */
    int    best_score[MFSK_STREAM_MAX_LISTS];
    double best_metric[MFSK_STREAM_MAX_LISTS];
    long long best_pos[MFSK_STREAM_MAX_LISTS];
};

mfsk_stream_det_t *mfsk_stream_det_new(const mfsk_t *m, const ofdm_frame_t *o,
                                       int pattern_len, int nsymb)
{
    int Nofdm = ofdm_frame_nofdm(o);
    int step = Nofdm / 8;
    if (step < 1 || Nofdm % step || nsymb < 1 || pattern_len < 1 ||
        pattern_len > MFSK_MAX_ACK_TONES || nsymb > MFSK_MAX_ACK_TONES || Nofdm > 2048)
        return NULL;
    mfsk_stream_det_t *d = calloc(1, sizeof(*d));
    if (!d) return NULL;
    d->m = m; d->o = o;
    d->Nofdm = Nofdm; d->step = step; d->S = Nofdm / step;
    d->pattern_len = pattern_len; d->nsymb = nsymb;
    d->ntone = m->nStreams * m->M;
    d->bb_cap = 2 * Nofdm;
    d->ring = (nsymb - 1) * d->S + 1;
    d->bb = calloc((size_t)d->bb_cap, sizeof(double complex));
    d->etot = calloc((size_t)d->ring * MFSK_PAT_SHIFTS, sizeof(double));
    d->e = calloc((size_t)d->ring * MFSK_PAT_SHIFTS * (size_t)d->ntone, sizeof(double));
    d->peak = calloc((size_t)d->ring * MFSK_PAT_SHIFTS * (size_t)m->nStreams, 1);
    if (!d->bb || !d->etot || !d->e || !d->peak || m->M > 127) { mfsk_stream_det_free(d); return NULL; }
    mfsk_stream_det_reset(d);
    return d;
}

void mfsk_stream_det_free(mfsk_stream_det_t *d)
{
    if (!d) return;
    free(d->bb); free(d->etot); free(d->e); free(d->peak);
    free(d);
}

void mfsk_stream_det_set_list(mfsk_stream_det_t *d, int idx, const int *tones, int threshold)
{
    if (!d || idx < 0 || idx >= MFSK_STREAM_MAX_LISTS) return;
    d->thr[idx] = tones ? threshold : 0;
    if (tones) {
        memcpy(d->tones[idx], tones, (size_t)d->pattern_len * sizeof(int));
        for (int p = 0; p < d->nsymb && p < MFSK_MAX_ACK_TONES; p++)
            d->expect[idx][p] = (signed char)((tones[p % d->pattern_len] + p * d->m->tone_hop_step) % d->m->M);
    }
    d->open[idx] = false;
    d->hold_until[idx] = -1;
    d->best_score[idx] = -1; d->best_metric[idx] = -1.0; d->best_pos[idx] = -1;
}

void mfsk_stream_det_reset(mfsk_stream_det_t *d)
{
    if (!d) return;
    d->nin = 0; d->npos = 0;
    for (int l = 0; l < MFSK_STREAM_MAX_LISTS; l++) {
        d->open[l] = false;
        d->hold_until[l] = -1;
        d->best_score[l] = -1; d->best_metric[l] = -1.0; d->best_pos[l] = -1;
    }
}

int mfsk_stream_det_span(const mfsk_stream_det_t *d) { return d ? d->nsymb * d->Nofdm : 0; }

void mfsk_stream_det_best(const mfsk_stream_det_t *d, int idx, int *score, long long *pos)
{
    int s = -1; long long p = -1;
    if (d && idx >= 0 && idx < MFSK_STREAM_MAX_LISTS) { s = d->best_score[idx]; p = d->best_pos[idx]; }
    if (score) *score = s < 0 ? 0 : s;
    if (pos) *pos = p;
}

/* The FFT at position k (samples k*step .. k*step + Nofdm - 1), read at every
 * shift: the energies the scoring looks up.  Exactly the batch detector's
 * per-(base, symbol) work. */
static void stream_fft(mfsk_stream_det_t *d, long long k)
{
    const ofdm_frame_t *o = d->o;
    const mfsk_t *m = d->m;
    double complex blk[2048], fftd[2][2048], bins[1024];
    long long s0 = k * d->step;
    for (int n = 0; n < d->Nofdm; n++) blk[n] = d->bb[(s0 + n) % d->bb_cap];
    pat_ffts(o, blk, d->Nofdm, fftd);
    int slot = (int)(k % d->ring);
    for (int si = 0; si < MFSK_PAT_SHIFTS; si++) {
        pat_bins(o, fftd, si, bins);
        double e_total = 0.0;
        for (int c = 0; c < o->Nc; c++) {
            double complex v = bins[c];
            e_total += creal(v) * creal(v) + cimag(v) * cimag(v);
        }
        d->etot[slot * MFSK_PAT_SHIFTS + si] = e_total;
        double *e = d->e + ((size_t)slot * MFSK_PAT_SHIFTS + (size_t)si) * (size_t)d->ntone;
        signed char *pk = d->peak + ((size_t)slot * MFSK_PAT_SHIFTS + (size_t)si) * (size_t)m->nStreams;
        for (int st = 0; st < m->nStreams; st++) {
            double peak_e = -1.0; int peak_t = -1;
            for (int t = 0; t < m->M; t++) {
                double complex v = bins[m->stream_offsets[st] + t];
                double et = creal(v) * creal(v) + cimag(v) * cimag(v);
                e[st * m->M + t] = et;
                if (et > peak_e) { peak_e = et; peak_t = t; }
            }
            /* the peak is the list's tone only if it carries energy */
            pk[st] = (signed char)(peak_e > 0.0 ? peak_t : -1);
        }
    }
}

/* Score every list at the start whose last symbol's FFT is position k, and
 * run the event logic.  Returns events written. */
static int stream_score(mfsk_stream_det_t *d, long long k, mfsk_stream_event_t *ev, int maxev)
{
    const mfsk_t *m = d->m;
    long long kb = k - (long long)(d->nsymb - 1) * d->S;   /* the start's position */
    if (kb < 0) return 0;
    long long pos = kb * d->step;
    int nev = 0;
    int slots[MFSK_MAX_ACK_TONES];
    for (int p = 0; p < d->nsymb; p++) slots[p] = (int)((kb + (long long)p * d->S) % d->ring);
    for (int l = 0; l < MFSK_STREAM_MAX_LISTS; l++) {
        if (d->thr[l] <= 0) continue;
        /* Matched symbols first, in integers; the E_target/E_total metric only
         * breaks ties, so it is summed only where the count could matter --
         * at the threshold, or at the best since the reset -- in the same
         * order as the batch detector, so the result is the same to the bit. */
        int matched[MFSK_PAT_SHIFTS], top = -1;
        for (int si = 0; si < MFSK_PAT_SHIFTS; si++) {
            int c = 0;
            const signed char *ex = d->expect[l];
            if (m->nStreams == 1) {
                for (int p = 0; p < d->nsymb; p++)
                    c += d->peak[slots[p] * MFSK_PAT_SHIFTS + si] == ex[p];
            } else {
                for (int p = 0; p < d->nsymb; p++) {
                    const signed char *pk = d->peak + ((size_t)slots[p] * MFSK_PAT_SHIFTS + (size_t)si) * (size_t)m->nStreams;
                    int streams = 0;
                    for (int st = 0; st < m->nStreams; st++) if (pk[st] == ex[p]) streams++;
                    if (streams == m->nStreams) c++;
                }
            }
            matched[si] = c;
            if (c > top) top = c;
        }
        int need = d->thr[l] < d->best_score[l] ? d->thr[l] : d->best_score[l];
        int best_m = -1; double best_x = -1.0;
        for (int si = 0; si < MFSK_PAT_SHIFTS; si++) {
            if (matched[si] < top) continue;           /* a lower count never wins */
            double metric = 0.0;
            if (top >= need)
                for (int p = 0; p < d->nsymb; p++) {
                    int slot = slots[p];
                    const double *e = d->e + ((size_t)slot * MFSK_PAT_SHIFTS + (size_t)si) * (size_t)d->ntone;
                    double e_total = d->etot[slot * MFSK_PAT_SHIFTS + si];
                    int actual = d->expect[l][p];
                    double e_target = 0.0;
                    for (int st = 0; st < m->nStreams; st++) e_target += e[st * m->M + actual];
                    if (e_total > 0.0) metric += e_target / e_total;
                }
            if (matched[si] > best_m || (matched[si] == best_m && metric > best_x)) { best_m = matched[si]; best_x = metric; }
        }
        if (best_m > d->best_score[l] || (best_m == d->best_score[l] && best_x > d->best_metric[l])) {
            d->best_score[l] = best_m; d->best_metric[l] = best_x; d->best_pos[l] = pos;
        }
        bool hit = best_m >= d->thr[l] && pos > d->hold_until[l];
        if (hit) {
            if (!d->open[l] || best_m > d->ev_score[l] ||
                (best_m == d->ev_score[l] && best_x > d->ev_metric[l])) {
                d->ev_score[l] = best_m; d->ev_metric[l] = best_x; d->ev_pos[l] = pos;
            }
            d->open[l] = true;
        } else if (d->open[l]) {
            d->open[l] = false;
            d->hold_until[l] = d->ev_pos[l] + (long long)d->nsymb * d->Nofdm;
            if (nev < maxev) {
                ev[nev].list = l; ev[nev].pos = d->ev_pos[l];
                ev[nev].score = d->ev_score[l]; ev[nev].metric = d->ev_metric[l];
                nev++;
            }
        }
    }
    return nev;
}

int mfsk_stream_det_push(mfsk_stream_det_t *d, const double complex *bb, int n,
                         mfsk_stream_event_t *ev, int maxev)
{
    if (!d || !bb || n <= 0) return 0;
    int nev = 0;
    for (int i = 0; i < n; i++) {
        d->bb[d->nin % d->bb_cap] = bb[i];
        d->nin++;
        /* position npos is ready once its Nofdm samples are in */
        while (d->npos * d->step + d->Nofdm <= d->nin) {
            stream_fft(d, d->npos);
            nev += stream_score(d, d->npos, ev ? ev + nev : NULL, ev ? maxev - nev : 0);
            d->npos++;
        }
    }
    return nev;
}
