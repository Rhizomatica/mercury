/* ldpc_speed -- CPU time of the OFDM modes' LDPC decoder, per code.
 *
 * The instrument behind docs/LDPC-FAST-FINDINGS.md: the stock decoder against
 * the fast one ([audio] rx_ldpc_fast) and each of its kernels, first on the
 * smallest target class (a Cortex-A53: Raspberry Pi Zero 2 W, Pi 3).  For
 * each code it times
 *   - a decode of pure noise, which never converges and runs max_iter
 *     iterations: the cost of a frame that fails, the expensive case;
 *   - a decode of a random codeword sent as BPSK over AWGN at a given
 *     Eb/N0, which usually converges: the cost of an ordinary frame.
 * CPU time of this process (CLOCK_PROCESS_CPUTIME_ID), one thread.
 *
 * Usage: ldpc_speed [EbN0_dB [reps_scale [mode]]]
 *   EbN0_dB    for the converging decodes (default 2.5)
 *   reps_scale multiplies the number of decodes per code (default 1;
 *              use 0.2 for a quick look, 3 for a steadier figure)
 *   mode       what to time, same inputs for all of them:
 *                stock                          run_ldpc_decoder() (default)
 *                flat | scalar                  ldpc_flat_decode(), the plain C loop
 *                sse2 | avx2 | avx512 | neon    ldpc_flat_decode(), that SIMD kernel
 *                simd                           the kernel ldpc_flat_new() picks
 *                a comma list (stock,flat,sse2,avx2,avx512) or "all": every
 *                  one on the same inputs in turn, three rounds each, the
 *                  fastest round counted, side by side
 *
 * The codes are those the OFDM modes open (modem/freedv/ofdm_mode.c):
 * H_128_256_5 DATAC0, H_256_512_4 DATAC13, H_256_768_22 DATAC15/DATAC16
 * (decoded here as the full code, not shortened), H_1024_2048_4f
 * DATAC3/DATAC4, H_IRA_3072_1536 QAM16N1, H_4096_8192_3d DATAC1,
 * H_16200_9720 DATAC17/QAM16C2 (and their W variants).
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "ldpc_codes.h"
#include "ldpc_flat.h"
#include "mpdecode_core.h"

static uint64_t g_s = 88172645463325252ULL;

static double urand(void)
{
  g_s ^= g_s << 13;
  g_s ^= g_s >> 7;
  g_s ^= g_s << 17;
  return (double)(g_s >> 11) * (1.0 / 9007199254740992.0);
}

static double gauss(void)
{
  double u = urand() + 1e-300, v = urand();
  return sqrt(-2.0 * log(u)) * cos(2.0 * M_PI * v);
}

static double now_cpu(void)
{
  struct timespec t;
  clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t);
  return (double)t.tv_sec + 1e-9 * (double)t.tv_nsec;
}

#define MAXMODE 8

static const char *g_modes[MAXMODE];
static int g_nm;

static void add_mode(const char *m) { if (g_nm < MAXMODE) g_modes[g_nm++] = m; }

int main(int argc, char **argv)
{
  static const char *names[] = {"H_128_256_5",    "H_256_512_4",     "H_256_768_22",
                                "H_1024_2048_4f", "H_IRA_3072_1536", "H_4096_8192_3d",
                                "H_16200_9720"};
  const int ncodes = (int)(sizeof(names) / sizeof(names[0]));
  double ebn0_db = argc > 1 ? atof(argv[1]) : 2.5;
  double scale = argc > 2 ? atof(argv[2]) : 1.0;
  if (scale <= 0.0) scale = 1.0;
  char *modearg = strdup(argc > 3 ? argv[3] : "stock");
  if (!strcmp(modearg, "all")) {
    add_mode("stock");
    add_mode("flat");
    const char *v[8];
    int nv = ldpc_flat_variants(v, 8);
    for (int i = 1; i < nv; i++) add_mode(v[i]);
  } else {
    for (char *t = strtok(modearg, ","); t; t = strtok(NULL, ",")) add_mode(t);
  }
  if (g_nm == 0) add_mode("stock");
  const int multi = g_nm > 1;
  const int rounds = multi ? 3 : 1;

  printf("# ldpc_speed: Eb/N0 %.2f dB for the converging decodes; CPU ms per decode, %s\n", ebn0_db,
         multi ? "fastest of 3 rounds, same inputs" : g_modes[0]);
  printf("%-16s %6s %6s %5s |", "code", "N", "M", "maxit");
  for (int m = 0; m < g_nm; m++) printf(" %9s", g_modes[m]);
  printf(" | what\n");
  for (int c = 0; c < ncodes; c++) {
    struct LDPC ldpc;
    ldpc_codes_setup(&ldpc, (char *)names[c]);
    int N = ldpc.CodeLength, M = ldpc.NumberParityBits, K = N - M;
    int reps = (int)((N > 8000 ? 6 : N > 2000 ? 20 : 100) * scale);
    if (reps < 2) reps = 2;
    float *fail_in = malloc(sizeof(float) * (size_t)N * (size_t)reps);
    float *conv_in = malloc(sizeof(float) * (size_t)N * (size_t)reps);
    float *llr = malloc(sizeof(float) * (size_t)N);
    uint8_t *out = malloc((size_t)N);
    unsigned char *ib = malloc((size_t)K), *pb = malloc((size_t)M);
    if (!fail_in || !conv_in || !llr || !out || !ib || !pb) return 1;
    double rate = (double)K / N;
    double sig = sqrt(1.0 / (2.0 * rate * pow(10.0, ebn0_db / 10.0)));
    for (int r = 0; r < reps; r++) {
      for (int i = 0; i < N; i++) fail_in[(size_t)r * N + i] = (float)(2.0 * gauss());
      for (int i = 0; i < K; i++) ib[i] = urand() < 0.5;
      encode(&ldpc, ib, pb);
      for (int i = 0; i < N; i++) {
        int b = i < K ? ib[i] : pb[i - K];
        double y = (b ? -1.0 : 1.0) + sig * gauss();
        conv_in[(size_t)r * N + i] = (float)(2.0 * y / (sig * sig));
      }
    }
    double t_fail[MAXMODE], t_conv[MAXMODE], it_fail[MAXMODE], it_conv[MAXMODE];
    int okc[MAXMODE];
    for (int m = 0; m < g_nm; m++) {
      const char *mode = g_modes[m];
      struct ldpc_flat *fl = NULL;
      int stock = !strcmp(mode, "stock");
      if (!stock) {
        fl = ldpc_flat_new_variant(&ldpc, !strcmp(mode, "flat") ? "scalar" : !strcmp(mode, "simd") ? "auto" : mode);
        if (!fl) {
          fprintf(stderr, "ldpc_speed: no kernel '%s' here\n", mode);
          return 1;
        }
      }
      t_fail[m] = t_conv[m] = 1e30;
      for (int rd = 0; rd < rounds; rd++) {
        int pcc = 0, itsum = 0;
        double t0 = now_cpu();
        for (int r = 0; r < reps; r++) {
          memcpy(llr, fail_in + (size_t)r * N, sizeof(float) * (size_t)N);
          itsum += stock ? run_ldpc_decoder(&ldpc, out, llr, &pcc) : ldpc_flat_decode(fl, &ldpc, out, llr, &pcc, NULL);
        }
        double tf = (now_cpu() - t0) / reps;
        if (tf < t_fail[m]) t_fail[m] = tf;
        it_fail[m] = (double)itsum / reps;
        int ok = 0;
        itsum = 0;
        t0 = now_cpu();
        for (int r = 0; r < reps; r++) {
          memcpy(llr, conv_in + (size_t)r * N, sizeof(float) * (size_t)N);
          itsum += stock ? run_ldpc_decoder(&ldpc, out, llr, &pcc) : ldpc_flat_decode(fl, &ldpc, out, llr, &pcc, NULL);
          ok += pcc == M;
        }
        double tc = (now_cpu() - t0) / reps;
        if (tc < t_conv[m]) t_conv[m] = tc;
        it_conv[m] = (double)itsum / reps;
        okc[m] = ok;
      }
      ldpc_flat_free(fl);
    }
    printf("%-16s %6d %6d %5d |", names[c], N, M, ldpc.max_iter);
    for (int m = 0; m < g_nm; m++) printf(" %9.2f", 1e3 * t_fail[m]);
    printf(" | fail (noise, %d iters), ms\n", (int)(it_fail[0] + 0.5));
    printf("%-16s %6s %6s %5s |", "", "", "", "");
    for (int m = 0; m < g_nm; m++) printf(" %9.2f", 1e3 * t_conv[m]);
    printf(" | converging, ms (%.1f iters, %d/%d ok)\n", it_conv[0], okc[0], reps);
    if (multi) {
      printf("%-16s %6s %6s %5s |", "", "", "", "");
      for (int m = 0; m < g_nm; m++) printf(" %8.2fx", t_fail[0] / t_fail[m]);
      printf(" | fail speed-up over %s\n", g_modes[0]);
    }
    free(fail_in);
    free(conv_in);
    free(llr);
    free(out);
    free(ib);
    free(pb);
  }
  return 0;
}
