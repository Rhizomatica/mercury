/*
 * 64-QAM in the OFDM modem: the mapper, the hard and soft demappers and the
 * decision-directed S/N estimate agree on one constellation, and a clean
 * frame of each experimental 64-QAM config (qam64c2, qam64c2w: no FreeDV
 * mode ID, the custom slot) comes back intact.
 *
 * The mapper (ofdm.c) and the soft demapper's table (mpdecode_core.c) are
 * written separately, as the 16-QAM ones are; a label that differs between
 * them would still decode at high S/N through the hard path and only cost
 * the LDPC decoder, so the LLR signs are checked point by point.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <complex.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "unity.h"
#include "codec2_ofdm.h"
#include "freedv_api.h"
#include "mpdecode_core.h"
#include "ofdm_internal.h"

void setUp(void) {}
void tearDown(void) {}

/* The 6 bits of index i, bits[5] the first sent (the MSB). */
static void index_bits(int i, int *bits) {
  for (int b = 0; b < 6; b++) bits[b] = (i >> b) & 1;
}

void test_mapper_round_trips_with_unit_energy_and_gray_labels(void) {
  complex float pt[64];
  double es = 0.0;
  for (int i = 0; i < 64; i++) {
    int bits[6], back[6];
    index_bits(i, bits);
    pt[i] = qam64_mod(bits);
    es += crealf(pt[i] * conjf(pt[i]));
    qam64_demod(pt[i], back, 1.0f);
    TEST_ASSERT_EQUAL_INT_ARRAY(bits, back, 6);
  }
  TEST_ASSERT_FLOAT_WITHIN(1e-4, 1.0, es / 64.0);
  /* Gray: grid neighbours (2 / sqrt(42) apart) differ in exactly one bit. */
  float d = 2.0f / sqrtf(42.0f);
  for (int i = 0; i < 64; i++)
    for (int j = i + 1; j < 64; j++)
      if (fabsf(cabsf(pt[i] - pt[j]) - d) < 1e-3f)
        TEST_ASSERT_EQUAL_INT(1, __builtin_popcount((unsigned)(i ^ j)));
}

void test_soft_demapper_agrees_with_the_mapper(void) {
  COMP sym[64];
  float amp[64], llr[64 * 6];
  for (int i = 0; i < 64; i++) {
    int bits[6];
    index_bits(i, bits);
    complex float p = qam64_mod(bits);
    sym[i].real = crealf(p);
    sym[i].imag = cimagf(p);
    amp[i] = 1.0f;
  }
  symbols_to_llrs(llr, sym, amp, 100.0f, 1.0f, 6, 64);
  /* llr > 0 is a 0; LLR k of a symbol is the k-th bit sent, bits[5 - k]. */
  for (int i = 0; i < 64; i++) {
    int bits[6];
    index_bits(i, bits);
    for (int k = 0; k < 6; k++) TEST_ASSERT_EQUAL_INT(bits[5 - k], llr[6 * i + k] < 0.0f);
  }
}

/* One input at a time takes the scalar path. Include partial groups,
 * exact batch boundaries and a few symbols beyond two QPSK batches. */
void test_soft_demapper_batches_match_single_symbols(void) {
  enum { N = 131 };
  static const int lengths[] = {1, 3, 4, 5, 15, 16, 17, 63, 64, 65, N};
  COMP sym[N];
  float amp[N], expected[6 * N], actual[6 * N + 1];
  for (int i = 0; i < N; ++i) {
    sym[i].real = ((37 * i) % 97 - 48) / 32.0f;
    sym[i].imag = ((19 * i) % 83 - 41) / 32.0f;
    amp[i] = (i % 23) / 16.0f;
  }
  for (int bps = 2; bps <= 6; bps += 2) {
    for (int i = 0; i < N; ++i)
      symbols_to_llrs(expected + bps * i, sym + i, amp + i, 3.0f, 1.0f, bps, 1);
    for (size_t j = 0; j < sizeof(lengths) / sizeof(lengths[0]); ++j) {
      int count = lengths[j] * bps;
      actual[count] = 12345.0f;
      symbols_to_llrs(actual, sym, amp, 3.0f, 1.0f, bps, lengths[j]);
      TEST_ASSERT_EQUAL_MEMORY(expected, actual, count * sizeof(float));
      TEST_ASSERT_EQUAL_FLOAT(12345.0f, actual[count]);
    }
  }
}

void test_decision_directed_estimate_reads_64qam(void) {
  enum { N = 4096 };
  static complex float rx[N];
  static float amp[N];
  uint32_t s = 12345u;
  /* 25 dB Es/No: sigma^2 per dimension is 10^-2.5 / 2. */
  double sigma = sqrt(pow(10.0, -2.5) / 2.0);
  for (int i = 0; i < N; i++) {
    int bits[6];
    s = s * 1664525u + 1013904223u;
    index_bits((int)(s >> 26), bits);
    double u1, u2;
    s = s * 1664525u + 1013904223u;
    u1 = ((s >> 8) + 0.5) / 16777216.0;
    s = s * 1664525u + 1013904223u;
    u2 = ((s >> 8) + 0.5) / 16777216.0;
    double r = sqrt(-2.0 * log(u1)) * sigma;
    rx[i] = qam64_mod(bits) + (float)(r * cos(2 * M_PI * u2)) + (float)(r * sin(2 * M_PI * u2)) * I;
    amp[i] = 1.0f;
  }
  TEST_ASSERT_FLOAT_WITHIN(1.0, 25.0, ofdm_esno_est_dd(6, rx, amp, N));
}

static struct freedv *open_config(const char *name, struct OFDM_CONFIG *config) {
  char mode[16];
  struct freedv_advanced adv;
  strcpy(mode, name);
  ofdm_init_mode(mode, config);
  memset(&adv, 0, sizeof(adv));
  adv.config = config;
  return freedv_open_advanced(FREEDV_MODE_DATA_CUSTOM, &adv);
}

static void clean_frame(const char *name, int payload_bytes) {
  static struct OFDM_CONFIG ctx, crx;
  struct freedv *tx = open_config(name, &ctx), *rx = open_config(name, &crx);
  TEST_ASSERT_NOT_NULL(tx);
  TEST_ASSERT_NOT_NULL(rx);
  freedv_set_frames_per_burst(tx, 1);
  freedv_set_frames_per_burst(rx, 1);
  int nbytes = freedv_get_bits_per_modem_frame(tx) / 8;
  TEST_ASSERT_EQUAL_INT(payload_bytes, nbytes - 2);

  int npre = freedv_get_n_tx_preamble_modem_samples(tx), ntx = freedv_get_n_tx_modem_samples(tx);
  int npost = freedv_get_n_tx_postamble_modem_samples(tx);
  int n = npre + ntx + npost, total = n + 3 * ntx;
  short *burst = calloc((size_t)total, sizeof(short));
  unsigned char *payload = malloc((size_t)nbytes), *out = malloc((size_t)nbytes);
  TEST_ASSERT_NOT_NULL(burst);
  for (int i = 0; i < nbytes - 2; i++) payload[i] = (unsigned char)(i * 37 + 11);
  uint16_t crc = freedv_gen_crc16(payload, nbytes - 2);
  payload[nbytes - 2] = (unsigned char)(crc >> 8);
  payload[nbytes - 1] = (unsigned char)(crc & 0xff);
  freedv_rawdatapreambletx(tx, burst);
  freedv_rawdatatx(tx, burst + npre, payload);
  freedv_rawdatapostambletx(tx, burst + npre + ntx);

  int got = 0;
  for (int pos = 0; pos + freedv_nin(rx) <= total && !got;) {
    int nin = freedv_nin(rx);
    if (freedv_rawdatarx(rx, out, burst + pos) == nbytes && !memcmp(out, payload, (size_t)nbytes)) got = 1;
    pos += nin;
  }
  TEST_ASSERT_TRUE_MESSAGE(got, name);
  free(burst);
  free(payload);
  free(out);
  freedv_close(tx);
  freedv_close(rx);
}

void test_qam64c2_clean_frame(void) { clean_frame("qam64c2", 1192); }
void test_qam64c2w_clean_frame(void) { clean_frame("qam64c2w", 1150); }

int main(void) {
  UNITY_BEGIN();
  RUN_TEST(test_mapper_round_trips_with_unit_energy_and_gray_labels);
  RUN_TEST(test_soft_demapper_agrees_with_the_mapper);
  RUN_TEST(test_soft_demapper_batches_match_single_symbols);
  RUN_TEST(test_decision_directed_estimate_reads_64qam);
  RUN_TEST(test_qam64c2_clean_frame);
  RUN_TEST(test_qam64c2w_clean_frame);
  return UNITY_END();
}
