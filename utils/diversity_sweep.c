/* diversity_sweep -- what would a second receiver buy? (discussion #532)
 *
 * Selection diversity at the physical layer: every burst goes through TWO
 * Watterson channels that differ only in their fading seed -- two receivers
 * whose antennas fade independently -- and each copy is decoded by its own
 * receiver.  Per point it counts the bursts receiver A delivered, receiver B
 * delivered, and either delivered (what Mercury would get by accepting
 * whichever copy decodes first, with no soft combining).
 *
 *   diversity_sweep <mode> <trials> <lo> <hi> <step> [channel] [seed] [corr]
 *
 * <mode> is a shipped OFDM data mode (datac15, datac4, datac3, datac1,
 * datac17, qam16c2, datac16...).  The axis is rung_sweep's: the S/N in 3 kHz
 * of a steady carrier at the transmitter's peak, the same at both receivers
 * (equal mean path loss; only the fading differs).
 *
 * Channels: a chanutil preset (ccir-poor, itur-mm, mpp, ...).  awgn is
 * accepted as a control: the two receivers then differ only in their noise,
 * which is the case where diversity buys the least.
 *
 * [corr]: "same" gives receiver B the SAME fading seed as A (fully correlated
 * fading, the bad case of two antennas too close together) so the gain can be
 * told apart from the independent-noise share of it.  Default: independent.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bench_common.h"
#include "chanutil.h"
#include "freedv_api.h"

#define FS 8000.0
#define COMMON_PEAK 4000.0
#define TONE_POWER (COMMON_PEAK * COMMON_PEAK / 2.0)

#define SEED_A 1234u
#define SEED_B 98765u

static bench_rng rngA, rngB, rngC;

static double seq_noise(void *ctx) { return bench_seq_next((bench_seq *)ctx); }

/* One burst from stream A, scaled to the common peak.  Returns its length
 * and its average power after scaling. */
static int make_burst(struct freedv *tx, short *burst, unsigned char *payload,
                      int nbytes, double *power) {
  bench_fill_payload(payload, nbytes, &rngA);
  int n = bench_make_burst(tx, burst, payload);
  double ps = 0.0, pk = 0.0;
  for (int i = 0; i < n; i++) {
    double v = (double)burst[i];
    ps += v * v;
    if (fabs(v) > pk) pk = fabs(v);
  }
  double g = pk > 0.0 ? COMMON_PEAK / pk : 1.0;
  for (int i = 0; i < n; i++) burst[i] = (short)lrint((double)burst[i] * g);
  *power = ps / n * g * g;
  return n;
}

/* Put one copy of the burst through its receiver's channel (or, on awgn,
 * through its own noise from `noise`) and decode it.  Returns 1 if the CRC
 * passed; *snr_out gets the S/N the copy actually had. */
static int receive_copy(struct freedv *rx, chanutil_t *ch, const short *burst,
                        short *noisy, int n, int nburst, double p, double s,
                        bench_rng *noise, unsigned char *out, double *snr_out) {
  double sigma;
  if (!ch) {
    sigma = sqrt(TONE_POWER / (pow(10.0, s / 10.0) * (3000.0 / (FS / 2.0))));
    for (int i = 0; i < n; i++) {
      double v = burst[i] + sigma * bench_rng_gauss(noise);
      noisy[i] = (short)lrint(v > 32767.0 ? 32767.0 : v < -32768.0 ? -32768.0 : v);
    }
    *snr_out = 10.0 * log10(p / (sigma * sigma * 3000.0 / (FS / 2.0)));
  } else {
    float m = 0.0f;
    memcpy(noisy, burst, sizeof(short) * (size_t)n);
    chanutil_run(ch, noisy, n, &m);
    sigma = sqrt(p / (pow(10.0, m / 10.0) * (3000.0 / (FS / 2.0))));
    *snr_out = m;
  }
  bench_seq tail = {0};
  bench_seq_init(&tail, &rngB, nburst + 8192);
  int saw = 0, got = 0;
  bench_run_burst(rx, noisy, n, nburst, sigma, out, seq_noise, &tail, &saw, &got, NULL, NULL);
  bench_seq_free(&tail);
  return got;
}

int main(int argc, char **argv) {
  if (argc < 6) {
    fprintf(stderr,
            "usage: %s <mode> <trials> <lo> <hi> <step> [channel] [seed] [same]\n"
            "  the axis is the S/N in 3 kHz of a steady carrier at the transmitter's peak\n"
            "  channel: a chanutil preset (ccir-poor = MPP, itur-mm, ...) or awgn\n"
            "  same: receiver B fades exactly like A (correlated antennas)\n",
            argv[0]);
    return 1;
  }
  const char *modename = argv[1];
  int trials = atoi(argv[2]);
  double lo = atof(argv[3]), hi = atof(argv[4]), step = atof(argv[5]);
  const char *channame = argc > 6 ? argv[6] : "ccir-poor";
  unsigned long long seed = argc > 7 ? strtoull(argv[7], NULL, 10) : 1357911131517ULL;
  int same = argc > 8 && strcmp(argv[8], "same") == 0;
  if (trials <= 0 || step <= 0.0) return 1;

  int chan = CHAN_AWGN;
  if (strcmp(channame, "awgn") != 0 && (chan = chanutil_preset_from_name(channame)) < 0) {
    fprintf(stderr, "unknown channel '%s'\n", channame);
    return 1;
  }
  int mode = bench_mode_from_name(modename);
  struct freedv *tx = mode < 0 ? NULL : freedv_open(mode);
  struct freedv *rxa = tx ? freedv_open(mode) : NULL;
  struct freedv *rxb = rxa ? freedv_open(mode) : NULL;
  if (!tx || !rxa || !rxb) {
    fprintf(stderr, "cannot open mode '%s'\n", modename);
    return 1;
  }
  freedv_set_frames_per_burst(tx, 1);
  freedv_set_frames_per_burst(rxa, 1);
  freedv_set_frames_per_burst(rxb, 1);

  int nbytes = freedv_get_bits_per_modem_frame(tx) / 8;
  int nburst = freedv_get_n_tx_preamble_modem_samples(tx) + freedv_get_n_tx_modem_samples(tx) +
               freedv_get_n_tx_postamble_modem_samples(tx);
  double secs = (double)nburst / FS;

  short *burst = malloc(sizeof(short) * (size_t)(nburst + 4));
  short *noisy = malloc(sizeof(short) * (size_t)(nburst + 4));
  unsigned char *payload = malloc((size_t)nbytes);
  unsigned char *out = malloc((size_t)nbytes + 8);
  if (!burst || !noisy || !payload || !out) return 1;

  /* The carrier's level constant on the faded path, as rung_sweep measures
   * it: calibrated on a static path, near noiseless. */
  bench_rng_seed(&rngA, seed);
  double a_tone = 0.0;
  for (int i = 0; i < 8; i++) {
    double p;
    int n = make_burst(tx, burst, payload, nbytes, &p);
    double u = 10.0 * log10(TONE_POWER / p);
    if (chan != CHAN_AWGN) {
      chanutil_t *ck = chanutil_open(CHAN_AWGN, -30.0f, 1234u);
      float m0 = 0.0f;
      if (!ck) return 1;
      chanutil_run(ck, burst, n, &m0);
      chanutil_close(ck);
      a_tone += ((double)m0 - 30.0 + u) / 8.0;
    }
  }

  printf("%s: burst %.2f s, channel %s, %s fading, %d trials\n", modename, secs,
         chan == CHAN_AWGN ? "awgn" : chanutil_preset_name(chan),
         chan == CHAN_AWGN ? "no" : same ? "correlated (same seed)" : "independent", trials);
  printf("  carrier S/N   S/N A    S/N B    rx A      rx B      A or B    both\n");

  for (double s = lo; s <= hi + 0.001; s += step) {
    bench_rng_seed(&rngA, seed + 1);
    bench_rng_seed(&rngB, seed + 2);
    bench_rng_seed(&rngC, seed + 3);
    chanutil_t *cha = NULL, *chb = NULL;
    if (chan != CHAN_AWGN) {
      cha = chanutil_open(chan, (float)(a_tone - s), SEED_A);
      chb = chanutil_open(chan, (float)(a_tone - s), same ? SEED_A : SEED_B);
      if (!cha || !chb) return 1;
    }
    int da = 0, db = 0, either = 0, both = 0;
    double sa = 0.0, sb = 0.0;
    for (int t = 0; t < trials; t++) {
      double p, ma, mb;
      int n = make_burst(tx, burst, payload, nbytes, &p);
      int ga = receive_copy(rxa, cha, burst, noisy, n, nburst, p, s, &rngA, out, &ma);
      int gb = receive_copy(rxb, chb, burst, noisy, n, nburst, p, s, &rngC, out, &mb);
      sa += ma;
      sb += mb;
      da += ga;
      db += gb;
      either += ga || gb;
      both += ga && gb;
    }
    if (cha) chanutil_close(cha);
    if (chb) chanutil_close(chb);
    printf("  %+7.1f     %+6.1f   %+6.1f   %3d/%-3d   %3d/%-3d   %3d/%-3d   %3d/%-3d\n", s, sa / trials,
           sb / trials, da, trials, db, trials, either, trials, both, trials);
    fflush(stdout);
  }

  freedv_close(tx);
  freedv_close(rxa);
  freedv_close(rxb);
  free(burst);
  free(noisy);
  free(payload);
  free(out);
  return 0;
}
