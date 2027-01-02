/*---------------------------------------------------------------------------*\

  FILE........: ofdm.c
  AUTHORS.....: David Rowe & Steve Sampson
  DATE CREATED: June 2017

  A Library of functions that implement a PSK OFDM modem, C port of
  the Octave functions in ofdm_lib.m

\*---------------------------------------------------------------------------*/

/*
  Copyright (C) 2017-2020 David Rowe

  All rights reserved.

  This program is free software; you can redistribute it and/or modify
  it under the terms of the GNU Lesser General Public License version 2.1, as
  published by the Free Software Foundation.  This program is
  distributed in the hope that it will be useful, but WITHOUT ANY
  WARRANTY; without even the implied warranty of MERCHANTABILITY or
  FITNESS FOR A PARTICULAR PURPOSE.  See the GNU General Public
  License for more details.

  You should have received a copy of the GNU Lesser General Public License
  along with this program; if not, see <http://www.gnu.org/licenses/>.
 */

#include <assert.h>
#include <complex.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "codec2_ofdm.h"
#include "comp.h"
#include "debug_alloc.h"
#include "filter.h"
#include "kiss_fft.h"
#ifdef HAVE_FFTW3F
#include <fftw3.h>
#include <pthread.h>
#endif
#include "machdep.h"
#include "ofdm_internal.h"
#include "wval.h"

#ifdef __EMBEDDED__
#include "codec2_math.h"
#endif /* __EMBEDDED__ */

/* Static Prototypes */

static float cnormf(complex float);
static void allocate_tx_bpf(struct OFDM *);
static void deallocate_tx_bpf(struct OFDM *);
static float find_carrier_centre(struct OFDM *ofdm);
static void allocate_rx_bpf(struct OFDM *);
static void deallocate_rx_bpf(struct OFDM *);
static void dft(struct OFDM *, complex float *, complex float *);
static void idft(struct OFDM *, complex float *, complex float *);
static complex float vector_sum(complex float *, int);
static int est_timing(struct OFDM *, complex float *, int, int, float *, int *,
                      int, int *);
static float est_freq_offset_pilot_corr(struct OFDM *, complex float *, int,
                                        int);
static bool acq_fold_grid_prepare(struct OFDM *, int *);
static bool acq_fold_prepare_search(struct OFDM *, int *);
static int ofdm_sync_search_core(struct OFDM *);
static void ofdm_demod_core(struct OFDM *, int *);

/* Defines */

#define max(a, b) (((a) > (b)) ? (a) : (b))
#define min(a, b) (((a) < (b)) ? (a) : (b))

/*
 * QPSK Quadrant bit-pair values - Gray Coded
 */
static const complex float qpsk[] = {1.0f + 0.0f * I, 0.0f + 1.0f * I,
                                     0.0f - 1.0f * I, -1.0f + 0.0f * I};

static const complex float qam16[] = {
    4.4721e-01 + 2.7756e-17 * I,  8.9443e-01 + 4.4721e-01 * I,
    8.9443e-01 - 4.4721e-01 * I,  1.3416e+00 + 1.1102e-16 * I,
    2.7756e-17 - 4.4721e-01 * I,  -4.4721e-01 - 8.9443e-01 * I,
    4.4721e-01 - 8.9443e-01 * I,  1.1102e-16 - 1.3416e+00 * I,
    -2.7756e-17 + 4.4721e-01 * I, 4.4721e-01 + 8.9443e-01 * I,
    -4.4721e-01 + 8.9443e-01 * I, -1.1102e-16 + 1.3416e+00 * I,
    -4.4721e-01 - 2.7756e-17 * I, -8.9443e-01 - 4.4721e-01 * I,
    -8.9443e-01 + 4.4721e-01 * I, -1.3416e+00 - 1.1102e-16 * I};

/*
 * These pilots are compatible with Octave version
 */
static const int8_t pilotvalues[] = {
    -1, -1, 1,  1,  -1, -1, -1, 1,  -1, 1,  -1, 1,  1,  1,  1,  1,
    1,  1,  1,  -1, -1, 1,  -1, 1,  -1, 1,  1,  1,  1,  1,  1,  1,
    1,  1,  1,  -1, 1,  1,  1,  1,  1,  -1, -1, -1, -1, -1, -1, 1,
    -1, 1,  -1, 1,  -1, -1, 1,  -1, 1,  1,  1,  1,  -1, 1,  -1, 1};

/* Local Functions ----------------------------------------------------------*/

static float cnormf(complex float val) {
  float realf = crealf(val);
  float imagf = cimagf(val);

  return realf * realf + imagf * imagf;
}

/*
 * Gray coded QPSK modulation function
 */
complex float qpsk_mod(int *bits) { return qpsk[(bits[1] << 1) | bits[0]]; }

/*
 * Gray coded QPSK demodulation function
 *
 * 01 | 00
 * ---+---
 * 11 | 10
 */
void qpsk_demod(complex float symbol, int *bits) {
  complex float rotate = symbol * cmplx(ROT45);

  bits[0] = crealf(rotate) <= 0.0f;
  bits[1] = cimagf(rotate) <= 0.0f;
}

complex float qam16_mod(int *bits) {
  return qam16[(bits[3] << 3) | (bits[2] << 2) | (bits[1] << 1) | bits[0]];
}

void qam16_demod(complex float symbol, int *bits, float amp_est) {
  float dist[16];
  int i;

  amp_est += 1E-12;  // prevent /0 errors
  symbol /= amp_est;

  for (i = 0; i < 16; i++) {
    dist[i] = cnormf(symbol - qam16[i]);
  }

  int row = 0;
  float mdist = 10000.0f;

  for (i = 0; i < 16; i++) {
    if (dist[i] < mdist) {
      mdist = dist[i];
      row = i;
    }
  }

  bits[0] = row & 1;
  bits[1] = (row >> 1) & 1;
  bits[2] = (row >> 2) & 1;
  bits[3] = (row >> 3) & 1;
}

/*
 * 64-QAM, square and Gray-labelled on each axis: bits 5..3 of the symbol's
 * index pick the in-phase level, bits 2..0 the quadrature one (bits[5] is
 * the first bit sent, as in qam16_mod()).  Levels {+-1, +-3, +-5, +-7} /
 * sqrt(42), unit average energy, indexed by their 3-bit Gray label: label
 * g sits at position p = 0..7 (level 2p - 7) where g = p ^ (p >> 1).  Its
 * soft demapper's table (mpdecode_core.c, S_matrix_qam64) is this one in
 * index order.
 */
#define QAM64_NORM 0.15430335f /* 1 / sqrt(42) */
static const float qam64_level[8] = {-7 * QAM64_NORM, -5 * QAM64_NORM, -1 * QAM64_NORM, -3 * QAM64_NORM,
                                     7 * QAM64_NORM,  5 * QAM64_NORM,  1 * QAM64_NORM,  3 * QAM64_NORM};

complex float qam64_mod(int *bits) {
  int i = (bits[5] << 2) | (bits[4] << 1) | bits[3];
  int q = (bits[2] << 2) | (bits[1] << 1) | bits[0];
  return qam64_level[i] + qam64_level[q] * I;
}

/* The nearest level's position on one axis, 0..7, for a value on the
 * constellation's scale (clamped before the cast: a NaN lands on 0). */
static int qam64_slice(float x) {
  float p = floorf((x / QAM64_NORM + 8.0f) * 0.5f);
  return !(p >= 0.0f) ? 0 : p > 7.0f ? 7 : (int)p;
}

/* The nearest point, sliced per axis: the square grid's nearest point is
 * the nearest level on each axis. */
static complex float qam64_nearest(complex float z) {
  int pi = qam64_slice(crealf(z)), pq = qam64_slice(cimagf(z));
  return (2 * pi - 7) * QAM64_NORM + (2 * pq - 7) * QAM64_NORM * I;
}

void qam64_demod(complex float symbol, int *bits, float amp_est) {
  amp_est += 1E-12;  // prevent /0 errors
  symbol /= amp_est;
  int pi = qam64_slice(crealf(symbol)), pq = qam64_slice(cimagf(symbol));
  int gi = pi ^ (pi >> 1), gq = pq ^ (pq >> 1);
  int row = (gi << 3) | gq;
  for (int b = 0; b < 6; b++) bits[b] = (row >> b) & 1;
}

/*
 * ------------
 * ofdm_create
 * ------------
 *
 * Returns OFDM data structure on success
 * Return NULL on fail
 *
 * If you want the defaults, call this with config structure
 * and the NC setting to 0. This will fill the structure with
 * default values of the original OFDM modem.
 */
struct OFDM *ofdm_create(const struct OFDM_CONFIG *config) {
  struct OFDM *ofdm;
  float tval;
  int i, j;

  ofdm = (struct OFDM *)CALLOC(1, sizeof(struct OFDM));
  assert(ofdm != NULL);

  if (config == NULL) {
    /* Fill in default values */

    strcpy(ofdm->mode, "700D");
    ofdm->nc = 17; /* Number of carriers */
    ofdm->np = 1;
    ofdm->ns = 8; /* Number of Symbols per modem frame */
    ofdm->ts = 0.018f;
    ofdm->rs = (1.0f / ofdm->ts); /* Modulation Symbol Rate */
    ofdm->tcp = .002f;            /* Cyclic Prefix duration */
    ofdm->tx_centre = 1500.0f;    /* TX Carrier Frequency */
    ofdm->rx_centre = 1500.0f;    /* RX Carrier Frequency */
    ofdm->fs = 8000.0f;           /* Sample rate */
    ofdm->ntxtbits = 4;
    ofdm->bps = 2; /* Bits per Symbol */
    ofdm->nuwbits =
        5 * ofdm->bps; /* default is 5 symbols of Unique Word bits */
    ofdm->bad_uw_errors = 3;
    ofdm->ftwindowwidth = 32;
    ofdm->timing_mx_thresh = 0.30f;
    ofdm->state_machine = "voice1";
    ofdm->edge_pilots = 1;
    ofdm->codename = "HRA_112_112";
    ofdm->EsNodB = 3.0;
    ofdm->amp_est_mode = 0;
    ofdm->cell_est = 0;
    ofdm->tx_bpf_en = true;
    ofdm->tx_bpf_proto = filtP650S900;
    ofdm->tx_bpf_proto_n = sizeof(filtP650S900) / sizeof(float);
    ofdm->rx_bpf_en = false;
    ofdm->amp_scale = 245E3;
    ofdm->clip_gain1 = 2.0;
    ofdm->clip_gain2 = 0.9;
    ofdm->clip_en = false;
    ofdm->foff_limiter = false;
    ofdm->data_mode = "";
    ofdm->fmin = -50.0; /* frequency minimum for ofdm acquisition range */
    ofdm->fmax = 50.0;  /* frequency maximum for ofdm acquisition range */
    memset(ofdm->tx_uw, 0, ofdm->nuwbits);
  } else {
    /* Use the users values */

    strcpy(ofdm->mode, config->mode);
    ofdm->nc = config->nc;   /* Number of carriers */
    ofdm->np = config->np;   /* Number of modem Frames per Packet */
    ofdm->ns = config->ns;   /* Number of Symbol frames */
    ofdm->bps = config->bps; /* Bits per Symbol */
    ofdm->ts = config->ts;
    ofdm->tcp = config->tcp;             /* Cyclic Prefix duration */
    ofdm->tx_centre = config->tx_centre; /* TX Centre Audio Frequency */
    ofdm->rx_centre = config->rx_centre; /* RX Centre Audio Frequency */
    ofdm->fs = config->fs;               /* Sample Frequency */
    ofdm->rs = config->rs;               /* Symbol Rate */
    ofdm->ntxtbits = config->txtbits;
    ofdm->nuwbits = config->nuwbits;
    ofdm->bad_uw_errors = config->bad_uw_errors;
    ofdm->ftwindowwidth = config->ftwindowwidth;
    ofdm->timing_mx_thresh = config->timing_mx_thresh;
    ofdm->state_machine = config->state_machine;
    ofdm->edge_pilots = config->edge_pilots;
    ofdm->codename = config->codename;
    ofdm->EsNodB = config->EsNodB;
    ofdm->amp_est_mode = config->amp_est_mode;
    ofdm->cell_est = config->cell_est;
    ofdm->tx_bpf_en = config->tx_bpf_en;
    ofdm->tx_bpf_proto = config->tx_bpf_proto;
    ofdm->tx_bpf_proto_n = config->tx_bpf_proto_n;
    ofdm->rx_bpf_en = config->rx_bpf_en;
    ofdm->foff_limiter = config->foff_limiter;
    ofdm->amp_scale = config->amp_scale;
    ofdm->clip_gain1 = config->clip_gain1;
    ofdm->clip_gain2 = config->clip_gain2;
    ofdm->clip_en = config->clip_en;
    memcpy(ofdm->tx_uw, config->tx_uw, ofdm->nuwbits);
    ofdm->data_mode = config->data_mode;
    ofdm->fmin =
        config->fmin; /* frequency minimum for ofdm acquisition range */
    ofdm->fmax =
        config->fmax; /* frequency maximum for ofdm acquisition range */
  }

  ofdm->cell_ifft = NULL;
  if (ofdm->cell_est == 3 || ofdm->cell_est == 4) {
    ofdm->cell_ifft = kiss_fft_alloc(2 * ofdm->nc, 1, NULL, NULL);
    if (!ofdm->cell_ifft) {
      ofdm->cell_est = ofdm->cell_est == 4 ? 2 : (ofdm->bps == 4 ? 1 : 0);
      /* Keep the fallback estimator and its original LLR scale together. */
      if (!strcmp(ofdm->mode, "datac1")) ofdm->EsNodB = 3.0f;
      if (!strcmp(ofdm->mode, "qam16c2") || !strcmp(ofdm->mode, "qam16c2w"))
        ofdm->EsNodB = 10.0f;
    }
  }
  ofdm->acq_fft_en = true; /* FFT acquisition search on by default */
  ofdm->acq_fold_en = false;
  ofdm->acq_fold_used = 0;
  ofdm->acq_fold_declined = 0;
  ofdm->acq_fold_test_fail_alloc_after = 0;
  for (i = 0; i < 2; i++) {
    ofdm->acq_fold_coarse_t[i] = 0;
    ofdm->acq_fold_coarse_f[i] = 0.0f;
    ofdm->acq_fold_coarse_mx[i] = 0.0f;
  }
  ofdm->acq_fold_inv = NULL;
  ofdm->acq_fold_inv_fftw = NULL;
  ofdm->acq_fold_buf = NULL;
  ofdm->acq_fold_nfft = 0;
  ofdm->acq_fold_tstep = 0;
  ofdm->acq_fold_inv_bytes = 0;
  ofdm->acq_fold_buf_bytes = 0;
  ofdm->acq_cache_pre.valid = false;
  ofdm->acq_cache_post.valid = false;

  ofdm->rs = (1.0f / ofdm->ts);            /* Modulation Symbol Rate */
  /* Rounded, not truncated: fs/rs and tcp*fs are whole numbers only on
     paper.  With i386's x87 precision datac14 (ts 0.018, tcp 0.005) came
     out 143.99... and 39.99..., truncated to m = 143 and ncp = 39 where
     every other build has 144 and 40 -- an i386 station could not talk to
     one -- and the assert below, re-truncating the same expression at
     another precision, aborted. */
  ofdm->m = (int)roundf(ofdm->fs * ofdm->ts);    /* 700D: 144 */
  ofdm->ncp = (int)roundf(ofdm->tcp * ofdm->fs); /* 700D: 16 */
  ofdm->inv_m = (1.0f / (float)ofdm->m);

  /* basic sanity checks */
  assert(fabsf(ofdm->fs / ofdm->rs - (float)ofdm->m) < 0.01f);
  assert(!strcmp(ofdm->state_machine, "voice1") ||
         !strcmp(ofdm->state_machine, "data") ||
         !strcmp(ofdm->state_machine, "voice2"));
  assert(ofdm->nuwbits <= MAX_UW_BITS);

  /* Copy constants into states */

  strcpy(ofdm->config.mode, ofdm->mode);
  ofdm->config.tx_centre = ofdm->tx_centre;
  ofdm->config.rx_centre = ofdm->rx_centre;
  ofdm->config.fs = ofdm->fs;
  ofdm->config.rs = ofdm->rs;
  ofdm->config.ts = ofdm->ts;
  ofdm->config.tcp = ofdm->tcp;
  ofdm->config.timing_mx_thresh = ofdm->timing_mx_thresh;
  ofdm->config.nc = ofdm->nc;
  ofdm->config.ns = ofdm->ns;
  ofdm->config.np = ofdm->np;
  ofdm->config.bps = ofdm->bps;
  ofdm->config.nuwbits = ofdm->nuwbits;
  ofdm->config.txtbits = ofdm->ntxtbits;
  ofdm->config.bad_uw_errors = ofdm->bad_uw_errors;
  ofdm->config.ftwindowwidth = ofdm->ftwindowwidth;
  ofdm->config.state_machine = ofdm->state_machine;
  ofdm->config.edge_pilots = ofdm->edge_pilots;
  ofdm->config.codename = ofdm->codename;
  ofdm->config.EsNodB = ofdm->EsNodB;
  ofdm->config.amp_est_mode = ofdm->amp_est_mode;
  ofdm->config.cell_est = ofdm->cell_est;
  ofdm->config.tx_bpf_en = ofdm->tx_bpf_en;
  ofdm->config.tx_bpf_proto = ofdm->tx_bpf_proto;
  ofdm->config.tx_bpf_proto_n = ofdm->tx_bpf_proto_n;
  ofdm->config.rx_bpf_en = ofdm->rx_bpf_en;
  ofdm->config.foff_limiter = ofdm->foff_limiter;
  ofdm->config.amp_scale = ofdm->amp_scale;
  ofdm->config.clip_gain1 = ofdm->clip_gain1;
  ofdm->config.clip_gain2 = ofdm->clip_gain2;
  ofdm->config.clip_en = ofdm->clip_en;
  memcpy(ofdm->config.tx_uw, ofdm->tx_uw, ofdm->nuwbits);
  ofdm->config.data_mode = ofdm->data_mode;
  ofdm->config.fmin = ofdm->fmin;
  ofdm->config.fmax = ofdm->fmax;

  /* Calculate sizes from config param */

  ofdm->bitsperframe =
      (ofdm->ns - 1) * (ofdm->nc * ofdm->bps);  // 238 for nc = 17
  ofdm->bitsperpacket = ofdm->np * ofdm->bitsperframe;
  ofdm->tpacket = (float)(ofdm->np * ofdm->ns) *
                  (ofdm->tcp + ofdm->ts); /* time for one packet */
  ofdm->rowsperframe = ofdm->bitsperframe / (ofdm->nc * ofdm->bps);
  ofdm->samplespersymbol = (ofdm->m + ofdm->ncp);
  ofdm->samplesperframe = ofdm->ns * ofdm->samplespersymbol;
  if (*ofdm->data_mode != 0)
    // in burst data modes we skip ahead one frame to jump over preamble
    ofdm->max_samplesperframe = 2 * ofdm->samplesperframe;
  else
    ofdm->max_samplesperframe =
        ofdm->samplesperframe + (ofdm->samplespersymbol / 4);
  /* extra storage at start of rxbuf to allow us to step back in time */
  if (strlen(ofdm->data_mode))
    ofdm->nrxbufhistory = (ofdm->np + 2) * ofdm->samplesperframe;
  else
    ofdm->nrxbufhistory = 0;
  ofdm->rxbufst = ofdm->nrxbufhistory;
  ofdm->nrxbufmin = 3 * ofdm->samplesperframe + 3 * ofdm->samplespersymbol;
  ofdm->nrxbuf = ofdm->nrxbufhistory + ofdm->nrxbufmin;

  ofdm->pilot_samples =
      (complex float *)MALLOC(sizeof(complex float) * ofdm->samplespersymbol);
  assert(ofdm->pilot_samples != NULL);

  ofdm->rxbuf = (complex float *)MALLOC(sizeof(complex float) * ofdm->nrxbuf);
  assert(ofdm->rxbuf != NULL);
  for (int i = 0; i < ofdm->nrxbuf; i++) ofdm->rxbuf[i] = 0;

  bool clip_ref = ofdm->cell_est == 3 && ofdm->bps == 4 && ofdm->clip_en;
  ofdm->pilots = (complex float *)MALLOC(sizeof(complex float) *
                                         (ofdm->nc + 2) * (clip_ref ? 2 : 1));
  assert(ofdm->pilots != NULL);

  /*
   * rx_sym is a 2D array of variable size
   *
   * allocate rx_sym row storage. It is a pointer to a pointer
   */
  ofdm->rx_sym = MALLOC(sizeof(complex float) * (ofdm->ns + 3));
  assert(ofdm->rx_sym != NULL);

  /* allocate rx_sym column storage */

  for (i = 0; i < (ofdm->ns + 3); i++) {
    ofdm->rx_sym[i] =
        (complex float *)MALLOC(sizeof(complex float) * (ofdm->nc + 2));
    assert(ofdm->rx_sym[i] != NULL);
  }

  /* The rest of these are 1D arrays of variable size */

  ofdm->rx_np = MALLOC(sizeof(complex float) * (ofdm->rowsperframe * ofdm->nc));
  assert(ofdm->rx_np != NULL);

  ofdm->rx_amp = MALLOC(sizeof(float) * (ofdm->rowsperframe * ofdm->nc));
  assert(ofdm->rx_amp != NULL);

  ofdm->aphase_est_pilot_log =
      MALLOC(sizeof(float) * (ofdm->rowsperframe * ofdm->nc));
  assert(ofdm->aphase_est_pilot_log != NULL);

  /* store complex BPSK pilot symbols */

  assert(sizeof(pilotvalues) >= (ofdm->nc + 2) * sizeof(int8_t));

  /* There are only 64 pilot values available */

  for (i = 0; i < (ofdm->nc + 2); i++) {
    ofdm->pilots[i] = ((float)pilotvalues[i]) + 0.0f * I;
  }
  if (ofdm->edge_pilots == 0) {
    ofdm->pilots[0] = ofdm->pilots[ofdm->nc + 1] = 0.0f;
  }
  /* carrier tables for up and down conversion */

  ofdm->doc = (TAU / (ofdm->fs / ofdm->rs));
  tval = ((float)ofdm->nc / 2.0f);
  ofdm->tx_nlower = roundf((ofdm->tx_centre / ofdm->rs) - tval) - 1.0f;
  ofdm->rx_nlower = roundf((ofdm->rx_centre / ofdm->rs) - tval) - 1.0f;

  /* Tx and Rx band pass filters */
  ofdm->tx_bpf = NULL;
  if (ofdm->tx_bpf_en) allocate_tx_bpf(ofdm);
  ofdm->rx_bpf = NULL;
  if (ofdm->rx_bpf_en) allocate_rx_bpf(ofdm);

  for (i = 0; i < ofdm->nrxbuf; i++) {
    ofdm->rxbuf[i] = 0.0f;
  }

  for (i = 0; i < (ofdm->ns + 3); i++) {
    for (j = 0; j < (ofdm->nc + 2); j++) {
      ofdm->rx_sym[i][j] = 0.0f;
    }
  }

  for (i = 0; i < ofdm->rowsperframe * ofdm->nc; i++) {
    ofdm->rx_np[i] = 0.0f;
  }

  for (i = 0; i < ofdm->rowsperframe; i++) {
    for (j = 0; j < ofdm->nc; j++) {
      ofdm->aphase_est_pilot_log[ofdm->nc * i + j] = 0.0f;
      ofdm->rx_amp[ofdm->nc * i + j] = 0.0f;
    }
  }

  /* default settings of options and states */

  ofdm->verbose = 0;
  ofdm->timing_en = true;
  ofdm->foff_est_en = true;
  ofdm->phase_est_en = true;
  ofdm->phase_est_bandwidth = high_bw;
  ofdm->phase_est_bandwidth_mode = AUTO_PHASE_EST;
  ofdm->packetsperburst = 0;  // default: never lose syn in raw data mode

  ofdm->coarse_foff_est_hz = 0.0f;
  ofdm->foff_est_gain = 0.1f;
  ofdm->foff_est_hz = 0.0f;
  ofdm->sample_point = 0;
  ofdm->timing_est = 0;
  ofdm->timing_valid = 0;
  ofdm->timing_mx = 0.0f;
  ofdm->nin = ofdm->samplesperframe;
  ofdm->mean_amp = 0.0f;
  ofdm->foff_metric = 0.0f;

  ofdm->fmin = -50.0f;
  ofdm->fmax = 50.0f;
  ofdm->freq_search_step = 5.0f;
  ofdm->freq_search_fine = 0.0f;

  /*
   * Unique Word symbol placement.  Note we need to group the UW
   * bits so they fit into symbols.  The LDPC decoder works on
   * symbols so we can't break up any symbols into UW/payload bits.
   */
  ofdm->uw_ind = MALLOC(sizeof(int) * ofdm->nuwbits);
  assert(ofdm->uw_ind != NULL);

  ofdm->uw_ind_sym = MALLOC(sizeof(int) * (ofdm->nuwbits / ofdm->bps));
  assert(ofdm->uw_ind_sym != NULL);

  /*
   * The Unique Word is placed in different indexes based on
   * the number of carriers requested.
   */
  int nuwsyms = ofdm->nuwbits / ofdm->bps;
  int Ndatasymsperframe = (ofdm->ns - 1) * ofdm->nc;
  int uw_step = ofdm->nc + 1;  // default step size
  int last_sym = floorf(nuwsyms * uw_step / ofdm->bps);
  if (last_sym >= ofdm->np * Ndatasymsperframe)
    uw_step = ofdm->nc - 1;  // try a different step
  last_sym = floorf(nuwsyms * uw_step / ofdm->bps);
  assert(last_sym <
         ofdm->np * Ndatasymsperframe);  // bail if we still can't fit them all

  for (i = 0, j = 0; i < nuwsyms; i++, j += ofdm->bps) {
    int val = floorf((i + 1) * uw_step / ofdm->bps);

    ofdm->uw_ind_sym[i] = val;  // symbol index

    for (int b = 0; b < ofdm->bps; b++) {
      ofdm->uw_ind[j + b] = (val * ofdm->bps) + b;
    }
  }

  // work out how many frames UW is spread over
  int symsperframe = ofdm->bitsperframe / ofdm->bps;
  ofdm->nuwframes =
      (int)ceilf((float)(ofdm->uw_ind_sym[nuwsyms - 1] + 1) / symsperframe);

  ofdm->tx_uw_syms =
      MALLOC(sizeof(complex float) * (ofdm->nuwbits / ofdm->bps));
  assert(ofdm->tx_uw_syms != NULL);
  for (int b = 0, s = 0; b < ofdm->nuwbits; b += ofdm->bps, s++) {
    int bits[ofdm->bps];
    for (int i = 0; i < ofdm->bps; i++)
      bits[ofdm->bps - 1 - i] = ofdm->tx_uw[b + i];
    if (ofdm->bps == 2) ofdm->tx_uw_syms[s] = qpsk_mod(bits);
    if (ofdm->bps == 4) ofdm->tx_uw_syms[s] = qam16_mod(bits);
    if (ofdm->bps == 6) ofdm->tx_uw_syms[s] = qam64_mod(bits);
  }

  /* sync state machine */

  ofdm->sync_state = search;
  ofdm->last_sync_state = search;

  ofdm->uw_errors = 0;
  ofdm->sync_counter = 0;
  ofdm->frame_count = 0;
  ofdm->sync_start = false;
  ofdm->sync_end = false;
  ofdm->sync_mode = autosync;
  ofdm->modem_frame = 0;

  /* create the OFDM pilot time-domain waveform */

  complex float *temp = MALLOC(sizeof(complex float) * ofdm->m);
  assert(temp != NULL);

  idft(ofdm, temp, ofdm->pilots);

  /*
   * pilot_samples is 160 samples, but timing and freq offset est
   * were found by experiment to work better without a cyclic
   * prefix, so we uses zeroes instead.
   */

  /* zero out Cyclic Prefix (CP) time-domain values */

  for (i = 0; i < ofdm->ncp; i++) {
    ofdm->pilot_samples[i] = 0.0f;
  }

  /* Now copy the whole thing after the above */

  for (i = ofdm->ncp, j = 0; j < ofdm->m; i++, j++) {
    ofdm->pilot_samples[i] = temp[j];
  }

  /* The first clipper acts on the known pilot, and can leave a
   * repeatable ripple as large as a weak echo. Undo it in the channel
   * estimate only. Keep the mean level for the data demapper. */
  ofdm->cell_pilots = ofdm->pilots;
  if (clip_ref && ofdm->tx_nlower == ofdm->rx_nlower) {
    complex float *ref = ofdm->pilots + ofdm->nc + 2;
    for (int k = 0; k < ofdm->m; k++)
      temp[k] *= ofdm->amp_scale * ofdm->clip_gain1;
    ofdm_clip(temp, OFDM_PEAK, ofdm->m);
    dft(ofdm, ref, temp);
    float mean = 0;
    for (int k = 1; k <= ofdm->nc; k++)
      mean += crealf(ref[k] * conjf(ofdm->pilots[k])) / ofdm->nc;
    for (int k = 1; k <= ofdm->nc; k++)
      ref[k] = cabsf(ref[k]) > 0.5f * mean ? mean / conjf(ref[k]) : ofdm->pilots[k];
    ofdm->cell_pilots = ref;
  }
  FREE(temp);

  /* calculate constant used to normalise timing correlation maximum */
  float acc = 0.0f;
  for (i = 0; i < ofdm->samplespersymbol; i++) {
    acc += cnormf(ofdm->pilot_samples[i]);
  }

  ofdm->timing_norm = ofdm->samplespersymbol * acc;
  ofdm->clock_offset_counter = 0;
  ofdm->dpsk_en = false;

  if (strlen(ofdm->data_mode)) {
    /* The fold caches these templates' spectra, so code that ever regenerates
     * them must clear acq_cache_pre.valid and acq_cache_post.valid. */
    ofdm->tx_preamble = (COMP *)malloc(sizeof(COMP) * ofdm->samplesperframe);
    assert(ofdm->tx_preamble != NULL);
    ofdm_generate_preamble(ofdm, ofdm->tx_preamble, 2);
    ofdm->tx_postamble = (COMP *)malloc(sizeof(COMP) * ofdm->samplesperframe);
    assert(ofdm->tx_postamble != NULL);
    ofdm_generate_preamble(ofdm, ofdm->tx_postamble, 3);
  }
  ofdm->postambledetectoren = !strcmp(ofdm->data_mode, "burst");

  return ofdm; /* Success */
}

static void allocate_tx_bpf(struct OFDM *ofdm) {
  ofdm->tx_bpf = MALLOC(sizeof(struct quisk_cfFilter));
  assert(ofdm->tx_bpf != NULL);
  assert(ofdm->tx_bpf_proto != NULL);
  assert(ofdm->tx_bpf_proto_n != 0);

  quisk_filt_cfInit(ofdm->tx_bpf, ofdm->tx_bpf_proto, ofdm->tx_bpf_proto_n);
  float tx_centre = ofdm->tx_centre;
  if (!strcmp(ofdm->mode, "datac4") || !strcmp(ofdm->mode, "datac13") ||
      !strcmp(ofdm->mode, "datac14") || !strcmp(ofdm->mode, "datac15") ||
      !strcmp(ofdm->mode, "datac16")) {
    // Centre the filter on the mean carrier freq, allows a narrower
    // filter to be used. Only really useful for very narrow, Nc odd
    // waveforms. TODO: make this feature config controlled
    tx_centre = find_carrier_centre(ofdm);
  }
  quisk_cfTune(ofdm->tx_bpf, tx_centre / ofdm->fs);
}

static void deallocate_tx_bpf(struct OFDM *ofdm) {
  assert(ofdm->tx_bpf != NULL);
  quisk_filt_destroy(ofdm->tx_bpf);
  FREE(ofdm->tx_bpf);
  ofdm->tx_bpf = NULL;
}

static float find_carrier_centre(struct OFDM *ofdm) {
  float rx_centre = 0.0;
  for (int c = 0; c < ofdm->nc + 2; c++)
    rx_centre += (ofdm->rx_nlower + c) * ofdm->doc;
  return (ofdm->fs / TAU) * rx_centre / (ofdm->nc + 2);
}

static void allocate_rx_bpf(struct OFDM *ofdm) {
  ofdm->rx_bpf = MALLOC(sizeof(struct quisk_cfFilter));
  assert(ofdm->rx_bpf != NULL);

  /* Receive bandpass filter; complex coefficients, center frequency, only
     really needed for very low SNR waveforms. TODO: make this config
     controlled. */

  if (!strcmp(ofdm->mode, "datac4") || !strcmp(ofdm->mode, "datac13") ||
      !strcmp(ofdm->mode, "datac14") || !strcmp(ofdm->mode, "datac15") ||
      !strcmp(ofdm->mode, "datac16")) {
    quisk_filt_cfInit(ofdm->rx_bpf, filtP200S400,
                      sizeof(filtP200S400) / sizeof(float));
    // centre the filter on the mean carrier freq, allows a narrower filter to
    // be used
    float rx_centre = find_carrier_centre(ofdm);
    // fprintf(stderr, " rx_centre: %f\n", rx_centre);
    quisk_cfTune(ofdm->rx_bpf, rx_centre / ofdm->fs);
  } else
    assert(0);
}

static void deallocate_rx_bpf(struct OFDM *ofdm) {
  assert(ofdm->rx_bpf != NULL);
  quisk_filt_destroy(ofdm->rx_bpf);
  FREE(ofdm->rx_bpf);
  ofdm->rx_bpf = NULL;
}

#ifdef HAVE_FFTW3F
/* FFTW's planner is global state: plan creation and destruction must be
 * serialised across demod threads. Execution needs no lock (each OFDM
 * has its own plans). fftwf_make_planner_thread_safe() would do it too,
 * but Debian ships that in libfftw3f_threads, not libfftw3f. */
static pthread_mutex_t acq_plan_lock = PTHREAD_MUTEX_INITIALIZER;
#endif

void ofdm_destroy(struct OFDM *ofdm) {
  int i;

  if (strlen(ofdm->data_mode)) {
    free(ofdm->tx_preamble);
    free(ofdm->tx_postamble);
  }
  if (ofdm->tx_bpf) {
    deallocate_tx_bpf(ofdm);
  }
  if (ofdm->rx_bpf) {
    deallocate_rx_bpf(ofdm);
  }
#ifdef HAVE_FFTW3F
  pthread_mutex_lock(&acq_plan_lock);
  if (ofdm->acq_fwd) fftwf_destroy_plan(ofdm->acq_fwd);
  if (ofdm->acq_fwd2) fftwf_destroy_plan(ofdm->acq_fwd2);
  if (ofdm->acq_inv) fftwf_destroy_plan(ofdm->acq_inv);
  pthread_mutex_unlock(&acq_plan_lock);
  if (ofdm->acq_buf) fftwf_free(ofdm->acq_buf);
#else
  if (ofdm->acq_fwd) KISS_FFT_FREE(ofdm->acq_fwd);
  if (ofdm->acq_inv) KISS_FFT_FREE(ofdm->acq_inv);
  if (ofdm->acq_buf) FREE(ofdm->acq_buf);
#endif
#ifdef HAVE_FFTW3F
  if (ofdm->acq_fold_inv_fftw) {
    pthread_mutex_lock(&acq_plan_lock);
    fftwf_destroy_plan((fftwf_plan)ofdm->acq_fold_inv_fftw);
    pthread_mutex_unlock(&acq_plan_lock);
  }
#endif
  if (ofdm->acq_fold_inv) KISS_FFT_FREE(ofdm->acq_fold_inv);
  if (ofdm->acq_fold_buf) FREE(ofdm->acq_fold_buf);
  if (ofdm->cell_ifft) KISS_FFT_FREE(ofdm->cell_ifft);

  FREE(ofdm->pilot_samples);
  FREE(ofdm->rxbuf);
  FREE(ofdm->pilots);

  for (i = 0; i < (ofdm->ns + 3); i++) { /* 2D array */
    FREE(ofdm->rx_sym[i]);
  }

  FREE(ofdm->rx_sym);
  FREE(ofdm->rx_np);
  FREE(ofdm->rx_amp);
  FREE(ofdm->aphase_est_pilot_log);
  FREE(ofdm->tx_uw_syms);
  FREE(ofdm->uw_ind);
  FREE(ofdm->uw_ind_sym);
  FREE(ofdm);
}

/*
 * Convert frequency domain into time domain
 *
 * This algorithm was optimized for speed
 */
static void idft(struct OFDM *ofdm, complex float *result,
                 complex float *vector) {
  int row, col;

  result[0] = 0.0f;

  for (col = 0; col < (ofdm->nc + 2); col++) {
    result[0] += vector[col];  // cexp(j0) == 1
  }

  result[0] *= ofdm->inv_m;

  for (row = 1; row < ofdm->m; row++) {
    complex float c = cmplx(ofdm->tx_nlower * ofdm->doc * row);
    complex float delta = cmplx(ofdm->doc * row);

    result[row] = 0.0f;

    for (col = 0; col < (ofdm->nc + 2); col++) {
      result[row] += (vector[col] * c);
      c *= delta;
    }

    result[row] *= ofdm->inv_m;
  }
}

/*
 * Convert time domain into frequency domain
 *
 * This algorithm was optimized for speed
 */
static void dft(struct OFDM *ofdm, complex float *result,
                complex float *vector) {
  int row, col;

  for (col = 0; col < (ofdm->nc + 2); col++) {
    result[col] = vector[0];  // conj(cexp(j0)) == 1
  }

  for (col = 0; col < (ofdm->nc + 2); col++) {
    float tval = (ofdm->rx_nlower + col) * ofdm->doc;
    complex float c = cmplxconj(tval);
    complex float delta = c;

    for (row = 1; row < ofdm->m; row++) {
      result[col] += (vector[row] * c);
      c *= delta;
    }
  }
}

static complex float vector_sum(complex float *a, int num_elements) {
  complex float sum = 0.0f;
  int i;

  for (i = 0; i < num_elements; i++) {
    sum += a[i];
  }

  return sum;
}

/* Determine if we can use vector ops below. Only for non-embedded platforms
   as double can be significantly slower on those.  */
#ifndef __EMBEDDED__
#if __GNUC__ > 4 ||   \
    (__GNUC__ == 4 && \
     (__GNUC_MINOR__ > 6 || (__GNUC_MINOR__ == 6 && __GNUC_PATCHLEVEL__ > 0)))
#define USE_VECTOR_OPS 1
#elif __clang_major__ > 3 || \
    (__clang_minor__ == 3 && \
     (__clang_minor__ > 7 || \
      (__clang_minor__ == 7 && __clang_patchlevel__ > 0)))
#define USE_VECTOR_OPS 1
#endif
#else
#include "codec2_math.h"
#endif /* __EMBEDDED__ */

#if USE_VECTOR_OPS
typedef float float4 __attribute__((vector_size(16)));
#endif /* USE_VECTOR_OPS */

static complex float ofdm_complex_dot_product(complex float *left,
                                              complex float *right,
                                              int numSamples) {
  complex float result = 0;

#if USE_VECTOR_OPS
  float *leftPtr = (float *)left;
  float *rightPtr = (float *)right;
  float4 accumPos = {0, 0, 0, 0};
  float4 accumNeg = {0, 0, 0, 0};
  float4 accumImag = {0, 0, 0, 0};
  float resultReal = 0;
  float resultImag = 0;
  int numBlocks = numSamples >> 1;
  for (int i = 0; i < numBlocks; i++) {
    /* Lay out vectors as follows:
        vec1 = rx[0].a, rx[0].b, rx[1].a, rx[1].b, ...
        vec2 = mvec[0].c, mvec[0].d, mvec[1].c, mvec1[1].d, ... */
    float4 vec1 = {leftPtr[0], leftPtr[1], leftPtr[2], leftPtr[3]};
    float4 vec2 = {rightPtr[0], rightPtr[1], rightPtr[2], rightPtr[3]};

    accumPos += vec1 * vec2;
    accumNeg -= vec1 * vec2;

    /* Lay out vec3 as { rx[0].b, rx[0].a, rx[1].b, rx[0].b, ... }.
        Multiply vec3 by vec2 to get us bc, ad, bc, ad
        and add to second accumulator. */
    float4 vec3 = {leftPtr[1], leftPtr[0], leftPtr[3], leftPtr[2]};
    accumImag += vec3 * vec2;

    /* Shift pointers forward by 4 (2 complex floats). */
    leftPtr += 4;
    rightPtr += 4;
  }

  /* dot product: (a + bi)(c + di) = (ac - bd) + i(bc + ad) */
  resultReal = accumPos[0] + accumNeg[1] + accumPos[2] + accumNeg[3];
  resultImag = accumImag[0] + accumImag[1] + accumImag[2] + accumImag[3];
  result = resultReal + I * resultImag;

  /* Add remaining values to corr that couldn't be vectorized above. */
  for (int i = numBlocks << 1; i < numSamples; i++) {
    result += left[i] * right[i];
  }
#elif __EMBEDDED__
  float resultReal = 0, resultImag = 0;
  codec2_complex_dot_product_f32((COMP *)left, (COMP *)right, numSamples,
                                 &resultReal, &resultImag);
  result = resultReal + I * resultImag;
#else
  for (int i = 0; i < numSamples; i++) {
    result += left[i] * right[i];
  }
#endif /* USE_VECTOR_OPS */

  return result;
}

/*
 * Correlates the OFDM pilot symbol samples with a window of received
 * samples to determine the most likely timing offset.  Combines two
 * frames pilots so we need at least Nsamperframe+M+Ncp samples in rx.
 *
 * Can be used for acquisition (coarse timing), and fine timing.
 *
 * Breaks when freq offset approaches +/- symbol rate (e.g
 * +/- 25 Hz for 700D).
 */
static int est_timing(struct OFDM *ofdm, complex float *rx, int length,
                      int fcoarse, float *timing_mx, int *timing_valid,
                      int step, int *echo) {
  complex float corr_st, corr_en;
  int Ncorr = length - (ofdm->samplesperframe + ofdm->samplespersymbol);
  float corr[Ncorr];
  int i, j;
  float acc = 0.0f;

  for (i = 0; i < length; i++) {
    acc += cnormf(rx[i]);
  }

  float av_level =
      1.0f / (2.0f * sqrtf(ofdm->timing_norm * acc / length) + 1E-12f);

  /* precompute the freq shift multiplied by pilot samples outside of main loop
   */

  PROFILE_VAR(wvecpilot);
  PROFILE_SAMPLE(wvecpilot);

  complex float wvec_pilot[ofdm->samplespersymbol];

  switch (fcoarse) {
    case -40:
      for (j = 0; j < ofdm->samplespersymbol; j++)
        wvec_pilot[j] = conjf(ofdm_wval[j] * ofdm->pilot_samples[j]);
      break;
    case 0:
      for (j = 0; j < ofdm->samplespersymbol; j++)
        wvec_pilot[j] = conjf(ofdm->pilot_samples[j]);
      break;
    case 40:
      for (j = 0; j < ofdm->samplespersymbol; j++)
        wvec_pilot[j] = ofdm_wval[j] * conjf(ofdm->pilot_samples[j]);
      break;
    default:
      assert(0);
  }

    /* use of __REAL__ provides a speed in increase of 10ms/frame during
       acquisition, however complex is fast enough for real time operation */

#if defined(__EMBEDDED__) && defined(__REAL__)
  float rx_real[length];
  float wvec_pilot_real[ofdm->samplespersymbol];
  float wvec_pilot_imag[ofdm->samplespersymbol];

  for (i = 0; i < length; i++) {
    rx_real[i] = crealf(rx[i]);
  }

  for (i = 0; i < ofdm->samplespersymbol; i++) {
    wvec_pilot_real[i] = crealf(wvec_pilot[i]);
    wvec_pilot_imag[i] = cimagf(wvec_pilot[i]);
  }

#endif
  PROFILE_SAMPLE_AND_LOG2(wvecpilot, "  wvecpilot");
  PROFILE_VAR(corr_start);
  PROFILE_SAMPLE(corr_start);

  for (i = 0; i < Ncorr; i += step) {
    corr_st = 0.0f;
    corr_en = 0.0f;

#ifdef __EMBEDDED__
#ifdef __REAL__
    float re, im;

    codec2_dot_product_f32(&rx_real[i], wvec_pilot_real, ofdm->samplespersymbol,
                           &re);
    codec2_dot_product_f32(&rx_real[i], wvec_pilot_imag, ofdm->samplespersymbol,
                           &im);
    corr_st = re + im * I;

    codec2_dot_product_f32(&rx_real[i + ofdm->samplesperframe], wvec_pilot_real,
                           ofdm->samplespersymbol, &re);
    codec2_dot_product_f32(&rx_real[i + ofdm->samplesperframe], wvec_pilot_imag,
                           ofdm->samplespersymbol, &im);
    corr_en = re + im * I;

#else
    float re, im;

    codec2_complex_dot_product_f32((COMP *)&rx[i], (COMP *)wvec_pilot,
                                   ofdm->samplespersymbol, &re, &im);
    corr_st = re + im * I;

    codec2_complex_dot_product_f32((COMP *)&rx[i + ofdm->samplesperframe],
                                   (COMP *)wvec_pilot, ofdm->samplespersymbol,
                                   &re, &im);
    corr_en = re + im * I;
#endif
#else
    corr_st =
        ofdm_complex_dot_product(&rx[i], wvec_pilot, ofdm->samplespersymbol);
    corr_en = ofdm_complex_dot_product(&rx[i + ofdm->samplesperframe],
                                       wvec_pilot, ofdm->samplespersymbol);
#endif  // __EMBEDDED__
    corr[i] = (cabsf(corr_st) + cabsf(corr_en)) * av_level;
  }

  PROFILE_SAMPLE_AND_LOG2(corr_start, "  corr");

  /* find the max magnitude and its index */

  int timing_est = 0;
  *timing_mx = 0.0f;

  for (i = 0; i < Ncorr; i += step) {
    if (corr[i] > *timing_mx) {
      *timing_mx = corr[i];
      timing_est = i;
    }
  }

  /* A second arrival can move the start of the common cyclic prefix
   * well past the strongest path. Only the fine search has all lags.
   * Ignore close peaks (< 1.25 ms at 8 kHz) and weak sidelobes: moving
   * the FFT for those can cost more than the small overlap it avoids. */
  if (echo) {
    assert(step == 1);
    *echo = 0;
    float second = 0.55f * (*timing_mx);
    for (i = 1; i < Ncorr - 1; ++i) {
      int d = abs(i - timing_est);
      if (d >= 10 && d <= ofdm->ncp - 4 && corr[i] > second &&
          corr[i] >= corr[i - 1] && corr[i] >= corr[i + 1]) {
        second = corr[i];
        *echo = i - timing_est;
      }
    }
  }

  // only declare timing valid if there are enough samples in rxbuf to
  // demodulate a frame
  *timing_valid =
      (cabsf(rx[timing_est]) > 0.0) && (*timing_mx > ofdm->timing_mx_thresh);

  if (ofdm->verbose > 2) {
    fprintf(stderr, "  av_level: %f  max: %f timing_est: %d timing_valid: %d\n",
            (double)av_level, (double)*timing_mx, timing_est, *timing_valid);
  }

  return timing_est;
}

/*
 * Determines frequency offset at current timing estimate, used for
 * coarse freq offset estimation during acquisition.  Works up to +/-
 * the symbol rate, e.g. +/- 25Hz for the FreeDV 700D configuration.
 */
static float est_freq_offset_pilot_corr(struct OFDM *ofdm, complex float *rx,
                                        int timing_est, int fcoarse) {
  int st = -20;
  int en = 20;
  float foff_est = 0.0f;
  float Cabs_max = 0.0f;

  /* precompute the freq shift multiplied by pilot samples outside of main loop
   */

  complex float wvec_pilot[ofdm->samplespersymbol];
  int j;

  switch (fcoarse) {
    case -40:
      for (j = 0; j < ofdm->samplespersymbol; j++)
        wvec_pilot[j] = conjf(ofdm_wval[j] * ofdm->pilot_samples[j]);
      break;
    case 0:
      for (j = 0; j < ofdm->samplespersymbol; j++)
        wvec_pilot[j] = conjf(ofdm->pilot_samples[j]);
      break;
    case 40:
      for (j = 0; j < ofdm->samplespersymbol; j++)
        wvec_pilot[j] = ofdm_wval[j] * conjf(ofdm->pilot_samples[j]);
      break;
    default:
      assert(0);
  }

  // sample sum of DFT magnitude of correlated signals at each freq offset and
  // look for peak
  for (int f = st; f < en; f++) {
    complex float corr_st = 0.0f;
    complex float corr_en = 0.0f;
    float tmp = TAU * f / ofdm->fs;
    complex float delta = cmplxconj(tmp);
    complex float w = cmplxconj(0.0f);
    int i;

    for (i = 0; i < ofdm->samplespersymbol; i++) {
      // "mix" down (correlate) the pilot sequences from frame with 0 Hz offset
      // pilot samples
      complex float csam = wvec_pilot[i] * w;
      int est = timing_est + i;

      corr_st += rx[est] * csam;
      corr_en += rx[est + ofdm->samplesperframe] * csam;
      w = w * delta;
    }

    float Cabs = cabsf(corr_st) + cabsf(corr_en);

    if (Cabs > Cabs_max) {
      Cabs_max = Cabs;
      foff_est = f;
    }
  }

  ofdm->foff_metric = 0.0f;  // not used in this version of freq est algorithm

  if (ofdm->verbose > 2) {
    fprintf(stderr, "cabs_max: %f  foff_est: %f\n", (double)Cabs_max,
            (double)foff_est);
  }

  return foff_est;
}

/*
 * ----------------------------------------------
 * ofdm_txframe - modulates one frame of symbols
 * ----------------------------------------------
 */
void ofdm_txframe(struct OFDM *ofdm, complex float *tx,
                  complex float *tx_sym_lin) {
  complex float aframe[ofdm->np * ofdm->ns][ofdm->nc + 2];
  complex float asymbol[ofdm->m];
  complex float asymbol_cp[ofdm->samplespersymbol];
  int i, j, k, m;

  /* initialize aframe to complex zero */

  for (i = 0; i < (ofdm->np * ofdm->ns); i++) {
    for (j = 0; j < (ofdm->nc + 2); j++) {
      aframe[i][j] = 0.0f;
    }
  }

  /*
   * Place symbols in multi-carrier frame with pilots
   * This will place boundary values of complex zero around data
   */
  int s = 0;
  for (int r = 0; r < ofdm->np * ofdm->ns; r++) {
    if ((r % ofdm->ns) == 0) {
      /* copy in a row of complex pilots to first row of each frame */
      for (i = 0; i < (ofdm->nc + 2); i++) {
        aframe[r][i] = ofdm->pilots[i];
      }
    } else {
      /* copy in the Nc complex data symbols with [0 Nc 0] or (Nc + 2) total */
      for (j = 1; j < (ofdm->nc + 1); j++) {
        aframe[r][j] = tx_sym_lin[s++];
        if (ofdm->dpsk_en == true) {
          aframe[r][j] *= aframe[r - 1][j];
        }
      }
    }
  }

  /* OFDM up-convert symbol by symbol so we can add CP */

  for (i = 0, m = 0; i < (ofdm->np * ofdm->ns);
       i++, m += ofdm->samplespersymbol) {
    idft(ofdm, asymbol, aframe[i]);

    /* Copy the last Ncp samples to the front */

    for (j = (ofdm->m - ofdm->ncp), k = 0; j < ofdm->m; j++, k++) {
      asymbol_cp[k] = asymbol[j];
    }

    /* Now copy the all samples for this row after it */

    for (j = ofdm->ncp, k = 0; k < ofdm->m; j++, k++) {
      asymbol_cp[j] = asymbol[k];
    }

    /* Now move row to the tx output */

    for (j = 0; j < ofdm->samplespersymbol; j++) {
      tx[m + j] = asymbol_cp[j];
    }
  }

  size_t samplesperpacket = ofdm->np * ofdm->samplesperframe;
  ofdm_hilbert_clipper(ofdm, tx, samplesperpacket);
}

/* Scale Tx signal and optionally apply two stage Hilbert clipper to improve
 * PAPR */
void ofdm_hilbert_clipper(struct OFDM *ofdm, complex float *tx, size_t n) {
  /* vanilla Tx output waveform should be about OFDM_PEAK */
  for (int i = 0; i < n; i++) tx[i] *= ofdm->amp_scale;

  if (ofdm->clip_en) {
    // this gain sets the drive into the Hilbert Clipper and sets PAPR
    for (int i = 0; i < n; i++) tx[i] *= ofdm->clip_gain1;
    ofdm_clip(tx, OFDM_PEAK, n);
  }

  /* BPF to remove out of band energy clipper introduces */
  if (ofdm->tx_bpf_en) {
    assert(ofdm->tx_bpf != NULL);
    complex float tx_filt[n];

    quisk_ccfFilter(tx, tx_filt, n, ofdm->tx_bpf);
    memmove(tx, tx_filt, n * sizeof(complex float));
  }

  /* BPF messes up peak levels, this gain gets back to approx OFDM_PEAK */
  if (ofdm->tx_bpf_en && ofdm->clip_en)
    for (int i = 0; i < n; i++) tx[i] *= ofdm->clip_gain2;

  /* a very small percentage of samples may still exceed OFDM_PEAK, in
     clipped or unclipped mode.  Lets remove them so we present consistent
     levels to the transmitter */

  ofdm_clip(tx, OFDM_PEAK, n);
}

struct OFDM_CONFIG *ofdm_get_config_param(struct OFDM *ofdm) {
  return &ofdm->config;
}
int ofdm_get_nin(struct OFDM *ofdm) { return ofdm->nin; }
int ofdm_get_samples_per_frame(struct OFDM *ofdm) {
  return ofdm->samplesperframe;
}
int ofdm_get_samples_per_packet(struct OFDM *ofdm) {
  return ofdm->samplesperframe * ofdm->np;
}
int ofdm_get_max_samples_per_frame(struct OFDM *ofdm) {
  return ofdm->max_samplesperframe;
}
int ofdm_get_bits_per_frame(struct OFDM *ofdm) { return ofdm->bitsperframe; }
int ofdm_get_bits_per_packet(struct OFDM *ofdm) { return ofdm->bitsperpacket; }
void ofdm_set_verbose(struct OFDM *ofdm, int level) { ofdm->verbose = level; }

void ofdm_set_timing_enable(struct OFDM *ofdm, bool val) {
  ofdm->timing_en = val;

  if (ofdm->timing_en == false) {
    /* manually set ideal timing instant */

    ofdm->sample_point = (ofdm->ncp - 1);
  }
}

int ofdm_get_phase_est_bandwidth_mode(struct OFDM *ofdm) {
  return ofdm->phase_est_bandwidth_mode; /* int version of enum */
}

void ofdm_set_phase_est_bandwidth_mode(struct OFDM *ofdm, int val) {
  assert((val == AUTO_PHASE_EST) || (val == LOCKED_PHASE_EST));
  ofdm->phase_est_bandwidth_mode = val;
}

void ofdm_set_foff_est_enable(struct OFDM *ofdm, bool val) {
  ofdm->foff_est_en = val;
}

void ofdm_set_phase_est_enable(struct OFDM *ofdm, bool val) {
  ofdm->phase_est_en = val;
}

void ofdm_set_acq_fft_enable(struct OFDM *ofdm, bool val) {
  ofdm->acq_fft_en = val;
  if (!val) ofdm->acq_fold_en = false;
}

bool ofdm_set_acq_fold_enable(struct OFDM *ofdm, bool val) {
  if (ofdm == NULL) return false;
  if (!val) {
    ofdm->acq_fold_en = false;
    return false;
  }
  if (!acq_fold_grid_prepare(ofdm, NULL)) {
    ofdm->acq_fold_en = false;
    return false;
  }
  ofdm->acq_fold_en = true;
  return true;
}

size_t ofdm_acq_fold_bytes(const struct OFDM *ofdm) {
  if (ofdm == NULL) return 0;
  return ofdm->acq_fold_inv_bytes + ofdm->acq_fold_buf_bytes;
}

void ofdm_acq_fold_test_fail_alloc(struct OFDM *ofdm, int n) {
  if (ofdm == NULL) return;
  ofdm->acq_fold_test_fail_alloc_after = (n > 0) ? n : 0;
}

void ofdm_set_timing_mx_thresh(struct OFDM *ofdm, float val) {
  ofdm->timing_mx_thresh = val;
  ofdm->config.timing_mx_thresh = val;
}

void ofdm_set_bad_uw_errors(struct OFDM *ofdm, int val) {
  ofdm->bad_uw_errors = val;
  ofdm->config.bad_uw_errors = val;
}

float ofdm_get_timing_mx_thresh(struct OFDM *ofdm) {
  return ofdm->timing_mx_thresh;
}

int ofdm_get_bad_uw_errors(struct OFDM *ofdm) { return ofdm->bad_uw_errors; }

/* Acquisition telemetry, for the offset study (utils/offset_acq_sweep.c):
 * the metric the acceptance threshold sees, and the two frequency estimates
 * the search produces -- the coarse one (the grid hypothesis plus its
 * refinement) and the tracked one.  Read-only: no behaviour changes. */
float ofdm_get_timing_mx(struct OFDM *ofdm) { return ofdm->timing_mx; }

float ofdm_get_coarse_foff_est_hz(struct OFDM *ofdm) {
  return ofdm->coarse_foff_est_hz;
}

float ofdm_get_foff_est_hz(struct OFDM *ofdm) { return ofdm->foff_est_hz; }

/* The span of the coarse frequency search.  The stock span is +-50 Hz
 * (ofdm_create), and it sets the window the acquisition can capture a
 * mistuned carrier from: the coarse grid steps 5 Hz over the span, and the
 * fine stage refines +-3 Hz around the winner, so the capture edge lands
 * about 5 Hz outside the span.  Wider costs one correlation pass per 5 Hz
 * of span, so this is bench-facing for the offset study
 * (utils/offset_acq_sweep.c, utils/idle_cpu_probe.c) until the span itself
 * is worth changing. */
void ofdm_set_freq_search_range(struct OFDM *ofdm, float fmin, float fmax) {
  if (fmin >= fmax) return;
  if (fmin < -1000.0f || fmax > 1000.0f) return;
  ofdm->fmin = fmin;
  ofdm->fmax = fmax;
}

/* The coarse grid's step, and the fine stage's half-width.  The step sets
 * how many correlation passes the coarse stage makes (one per hypothesis),
 * so a wider span can be had for less CPU by stepping more coarsely -- if
 * the fine stage's window is then wide enough to cover the coarse grid's
 * uncertainty.  Bench-facing, with the span: utils/offset_acq_sweep.c. */
void ofdm_set_freq_search_step(struct OFDM *ofdm, float hz) {
  if (hz < 1.0f || hz > 40.0f) return;
  ofdm->freq_search_step = hz;
}

void ofdm_set_freq_search_fine(struct OFDM *ofdm, float hz) {
  if (hz < 0.0f || hz > 100.0f) return;
  ofdm->freq_search_fine = hz;
}

void ofdm_set_tx_clip_config(struct OFDM *ofdm, bool clip_en, float gain1,
                             float gain2, float amp_scale) {
  if (clip_en && ofdm->tx_bpf_en && ofdm->tx_bpf == NULL)
    allocate_tx_bpf(ofdm); /* the clipper asserts on a missing BPF */
  ofdm->clip_en = clip_en;
  ofdm->clip_gain1 = gain1;
  ofdm->clip_gain2 = gain2;
  ofdm->amp_scale = amp_scale;
}
void ofdm_set_off_est_hz(struct OFDM *ofdm, float val) {
  ofdm->foff_est_hz = val;
}

void ofdm_set_tx_bpf(struct OFDM *ofdm, bool val) {
  if (val == true) {
    if (ofdm->tx_bpf == NULL) allocate_tx_bpf(ofdm);

    ofdm->tx_bpf_en = true;
  } else {
    if (ofdm->tx_bpf != NULL) deallocate_tx_bpf(ofdm);

    ofdm->tx_bpf_en = false;
  }
}

void ofdm_set_dpsk(struct OFDM *ofdm, bool val) { ofdm->dpsk_en = val; }

// select burst mode, and set packets per burst
void ofdm_set_packets_per_burst(struct OFDM *ofdm, int packetsperburst) {
  ofdm->data_mode = "burst";
  ofdm->packetsperburst = packetsperburst;
  ofdm->postambledetectoren = true;
}

/*
 * --------------------------------------
 * ofdm_mod - modulates one frame of bits
 * --------------------------------------
 */
void ofdm_mod(struct OFDM *ofdm, COMP *result, const int *tx_bits) {
  int length = ofdm->bitsperpacket / ofdm->bps;
  complex float *tx =
      (complex float *)result;  // complex has same memory layout
  complex float tx_sym_lin[length];

  assert((ofdm->bps == 2) || (ofdm->bps == 4) || (ofdm->bps == 6));
  for (int b = 0, s = 0; b < ofdm->bitsperpacket; b += ofdm->bps, s++) {
    int bits[ofdm->bps];
    for (int i = 0; i < ofdm->bps; i++)
      bits[ofdm->bps - 1 - i] = tx_bits[b + i] & 0x1;
    if (ofdm->bps == 2) tx_sym_lin[s] = qpsk_mod(bits);
    if (ofdm->bps == 4) tx_sym_lin[s] = qam16_mod(bits);
    if (ofdm->bps == 6) tx_sym_lin[s] = qam64_mod(bits);
  }

  ofdm_txframe(ofdm, tx, tx_sym_lin);
}

/*
 * ----------------------------------------------------------------------------------
 * ofdm_sync_search - attempts to find coarse sync parameters for modem initial
 * sync
 * ----------------------------------------------------------------------------------
 */

/*
 * This is a wrapper to maintain the older functionality
 * with an array of COMPs as input
 */
int ofdm_sync_search(struct OFDM *ofdm, COMP *rxbuf_in) {
  /*
   * insert latest input samples into rxbuf
   * so it is primed for when we have to call ofdm_demod()
   */

  /* note can't use memcpy when src and dest overlap */
  memmove(&ofdm->rxbuf[0], &ofdm->rxbuf[ofdm->nin],
          (ofdm->nrxbuf - ofdm->nin) * sizeof(complex float));
  memmove(&ofdm->rxbuf[(ofdm->nrxbuf - ofdm->nin)], rxbuf_in,
          ofdm->nin * sizeof(complex float));

  return (ofdm_sync_search_core(ofdm));
}

/*
 * This is a wrapper to reduce memory allocated.
 * This works with ofdm_demod and freedv_api. Gain is not used here.
 */
int ofdm_sync_search_shorts(struct OFDM *ofdm, short *rxbuf_in, float gain) {
  int i, j;

  /* shift the buffer left based on nin */

  memmove(&ofdm->rxbuf[0], &ofdm->rxbuf[ofdm->nin],
          (ofdm->nrxbuf - ofdm->nin) * sizeof(complex float));

  /* insert latest input samples onto tail of rxbuf */

  for (j = 0, i = (ofdm->nrxbuf - ofdm->nin); i < ofdm->nrxbuf; j++, i++) {
    ofdm->rxbuf[i] = ((float)rxbuf_in[j] / 32767.0f);
  }

  return ofdm_sync_search_core(ofdm);
}

/* ---- FFT-accelerated joint timing/frequency search (Mercury) ----------
 *
 * est_timing_and_freq() below evaluates, for every frequency hypothesis w and
 * every timing offset t,
 *
 *     c_w[t] = sum_i rx[t+i] * conj(known[i] * e^{jwi})
 *
 * by direct dot product.  That is Nfreq * (Ncorr/tstep) * Npsam complex MACs,
 * and on an idle receiver -- searching continuously for a preamble that is not
 * there -- it measured 90 % of all RX CPU (issue #162: 100 % of a Pi 4 core,
 * with the audio backlog starting before any session existed).
 *
 * The inner expression is a cross-correlation, so for each hypothesis
 *
 *     c_w = IFFT( FFT(rx) . conj(FFT(g_w)) ),    g_w[i] = known[i] * e^{jwi}
 *
 * and multiplying by e^{jwi} in time is a rotation in frequency, so FFT(g_w)
 * is FFT(known) rotated by w's bin index.  One template transform therefore
 * serves every hypothesis.
 *
 * The transform length is not free.  It must be >= Nrx (so no correlation lag
 * wraps onto real data) AND must make fstep an exact number of bins (or the
 * rotation is not a rotation).  fs/fstep = 1600 for the coarse stage but
 * Nrx = 1760, so the smallest workable length is 3200, where 5 Hz is exactly
 * two bins.  Across every mode in ofdm_mode.c this lands on 1600 or 3200, both
 * of which factor into 2s and 5s -- comfortable for kiss_fft's mixed radix.
 *
 * Returns false when no suitable length exists (fstep not dividing fs, or the
 * transform getting silly), and the caller falls back to brute force.  The
 * fine stage does that: its fstep of 1 Hz would demand an 8000-point transform
 * to save 35 dot products.  When acq_fold_en is enabled for burst modes,
 * acq_fold_search_burst() below replaces this per-sequence coarse pass with a
 * folded-spectrum pass that shares the receive-window forward transform and
 * caches the template spectra.
 */

/* Coarse timing step (samples) for two-stage burst acquisition. */
#define OFDM_ACQ_COARSE_TSTEP 4
/* Minimum brute-force work before the transforms are worth their overhead
 * (checked by both est_timing_and_freq_fft and acq_fold_prepare_search). */
#define OFDM_ACQ_FFT_MIN_DOTS 512
/* Refuse to allocate a silly transform. */
#define OFDM_ACQ_FFT_MAX 16384

static bool acq_fold_test_alloc_ok(struct OFDM *ofdm) {
  if (ofdm->acq_fold_test_fail_alloc_after > 0) {
    if (--ofdm->acq_fold_test_fail_alloc_after == 0) return false;
  }
  return true;
}

static bool acq_fft_len(struct OFDM *ofdm, int Nrx, float fstep, int *nfft_out) {
  if (fstep <= 0.0f) return false;
  double per = (double)ofdm->fs / (double)fstep; /* samples for one fstep bin */
  int base = (int)lrint(per);
  if (base <= 0 || fabs(per - (double)base) > 1e-6) return false; /* not exact */
  long n = (long)base * ((Nrx + base - 1) / base);
  if (n < Nrx || n > OFDM_ACQ_FFT_MAX) return false;
  *nfft_out = (int)n;
  return true;
}

static bool acq_fft_prepare_inner(struct OFDM *ofdm, int nfft,
                                  bool fold_setup) {
#ifdef HAVE_FFTW3F
  if (ofdm->acq_nfft == nfft && ofdm->acq_fwd && ofdm->acq_fwd2 && ofdm->acq_inv && ofdm->acq_buf)
    return true;

  pthread_mutex_lock(&acq_plan_lock);
  if (ofdm->acq_fwd) { fftwf_destroy_plan(ofdm->acq_fwd); ofdm->acq_fwd = NULL; }
  if (ofdm->acq_fwd2) { fftwf_destroy_plan(ofdm->acq_fwd2); ofdm->acq_fwd2 = NULL; }
  if (ofdm->acq_inv) { fftwf_destroy_plan(ofdm->acq_inv); ofdm->acq_inv = NULL; }
  pthread_mutex_unlock(&acq_plan_lock);
  if (ofdm->acq_buf) { fftwf_free(ofdm->acq_buf); ofdm->acq_buf = NULL; }
  ofdm->acq_nfft = 0;

  if (fold_setup && !acq_fold_test_alloc_ok(ofdm)) return false;
  fftwf_complex *buf = fftwf_malloc(sizeof(fftwf_complex) * 6 * nfft);
  if (!buf)
    return false;                       /* caller falls back to brute force */
  fftwf_complex *a = buf, *A = a + nfft, *b = A + nfft, *B = b + nfft, *C = B + nfft, *c = C + nfft;
  /* ESTIMATE, not MEASURE: planning is ~1 ms instead of ~0.3 s per size,
   * the choice is deterministic (the same input cannot sync differently
   * run to run), and execution keeps most of the win. Two forward plans
   * (one per array pair): a plan must not be executed concurrently. */
  pthread_mutex_lock(&acq_plan_lock);
  fftwf_plan fwd = NULL, fwd_kn = NULL, inv = NULL;
  if (!fold_setup || acq_fold_test_alloc_ok(ofdm))
    fwd = fftwf_plan_dft_1d(nfft, a, A, FFTW_FORWARD, FFTW_ESTIMATE);
  if (fwd && (!fold_setup || acq_fold_test_alloc_ok(ofdm)))
    fwd_kn = fftwf_plan_dft_1d(nfft, b, B, FFTW_FORWARD, FFTW_ESTIMATE);
  if (fwd_kn && (!fold_setup || acq_fold_test_alloc_ok(ofdm)))
    inv = fftwf_plan_dft_1d(nfft, C, c, FFTW_BACKWARD, FFTW_ESTIMATE);
  if (!fwd || !fwd_kn || !inv) {
    if (fwd) fftwf_destroy_plan(fwd);
    if (fwd_kn) fftwf_destroy_plan(fwd_kn);
    if (inv) fftwf_destroy_plan(inv);
    pthread_mutex_unlock(&acq_plan_lock);
    fftwf_free(buf);
    return false;                       /* caller falls back to brute force */
  }
  pthread_mutex_unlock(&acq_plan_lock);
  ofdm->acq_fwd = fwd;
  ofdm->acq_fwd2 = fwd_kn;
  ofdm->acq_inv = inv;
  ofdm->acq_buf = buf;
  ofdm->acq_nfft = nfft;
  return true;
#else
  if (ofdm->acq_nfft == nfft && ofdm->acq_fwd && ofdm->acq_inv && ofdm->acq_buf)
    return true;

  if (ofdm->acq_fwd) { KISS_FFT_FREE(ofdm->acq_fwd); ofdm->acq_fwd = NULL; }
  if (ofdm->acq_inv) { KISS_FFT_FREE(ofdm->acq_inv); ofdm->acq_inv = NULL; }
  if (ofdm->acq_buf) { FREE(ofdm->acq_buf); ofdm->acq_buf = NULL; }
  ofdm->acq_nfft = 0;

  kiss_fft_cfg fwd = NULL;
  kiss_fft_cfg inv = NULL;
  kiss_fft_cpx *buf = NULL;
  if (!fold_setup || acq_fold_test_alloc_ok(ofdm))
    fwd = kiss_fft_alloc(nfft, 0, NULL, NULL);
  if (fwd && (!fold_setup || acq_fold_test_alloc_ok(ofdm)))
    inv = kiss_fft_alloc(nfft, 1, NULL, NULL);
  if (inv && (!fold_setup || acq_fold_test_alloc_ok(ofdm)))
    buf = (kiss_fft_cpx *)MALLOC(sizeof(kiss_fft_cpx) * 6 * (size_t)nfft);
  if (!fwd || !inv || !buf) {
    if (fwd) KISS_FFT_FREE(fwd);
    if (inv) KISS_FFT_FREE(inv);
    if (buf) FREE(buf);
    return false;                       /* caller falls back to brute force */
  }
  ofdm->acq_fwd = fwd;
  ofdm->acq_inv = inv;
  ofdm->acq_buf = buf;
  ofdm->acq_nfft = nfft;
  return true;
#endif
}

static bool acq_fft_prepare(struct OFDM *ofdm, int nfft) {
  return acq_fft_prepare_inner(ofdm, nfft, false);
}

/* FFTW plans bind to the six-array acquisition workspace at creation.
 * The folded search caches a template spectrum outside that workspace. */
static void acq_fft_forward_rx(struct OFDM *ofdm) {
#ifdef HAVE_FFTW3F
  fftwf_execute((fftwf_plan)ofdm->acq_fwd);
#else
  kiss_fft_cpx *a = ofdm->acq_buf;
  kiss_fft((kiss_fft_cfg)ofdm->acq_fwd, a, a + ofdm->acq_nfft);
#endif
}

static void acq_fft_forward_template(struct OFDM *ofdm, kiss_fft_cpx *dst) {
  int nfft = ofdm->acq_nfft;
  kiss_fft_cpx *b = (kiss_fft_cpx *)ofdm->acq_buf + 2 * nfft;
#ifdef HAVE_FFTW3F
  kiss_fft_cpx *B = b + nfft;
  fftwf_execute((fftwf_plan)ofdm->acq_fwd2);
  if (dst != B) memcpy(dst, B, (size_t)nfft * sizeof(*B));
#else
  kiss_fft((kiss_fft_cfg)ofdm->acq_fwd, b, dst);
#endif
}

/* C[k] = A[k] * conj(B[(k - k0) mod nfft]) for k = 0..nfft-1, over interleaved
 * (re, im) floats: the product spectrum of one frequency hypothesis.  The
 * rotation by k0 bins is two contiguous runs, not a modulo per element, so the
 * compiler can vectorise them; every element is still the same two-product
 * sums as before, in the same order, so the result is bit for bit unchanged.
 * A, B and C must not overlap.  Any integer k0 is accepted.  Exposed for
 * tests/modem/test_acq_rotate_mul.c. */
void ofdm_acq_rotate_mul(const float *restrict A, const float *restrict B,
                         float *restrict C, int nfft, int k0) {
  int s0 = (-k0) % nfft; /* B index for k = 0 */
  if (s0 < 0) s0 += nfft;
  const int n1 = nfft - s0; /* k < n1 reads B[s0 + k]; the rest wraps to B[k - n1] */
  for (int k = 0; k < n1; k++) {
    float ar = A[2 * k], ai = A[2 * k + 1];
    float br = B[2 * (s0 + k)], bi = B[2 * (s0 + k) + 1];
    C[2 * k] = ar * br + ai * bi;
    C[2 * k + 1] = ai * br - ar * bi;
  }
  for (int k = n1; k < nfft; k++) {
    float ar = A[2 * k], ai = A[2 * k + 1];
    float br = B[2 * (k - n1)], bi = B[2 * (k - n1) + 1];
    C[2 * k] = ar * br + ai * bi;
    C[2 * k + 1] = ai * br - ar * bi;
  }
}

static bool est_timing_and_freq_fft(struct OFDM *ofdm, int *t_est,
                                    float *foff_est, float *mx_out,
                                    complex float *rx, int Nrx,
                                    complex float *known_samples, int Npsam,
                                    int tstep, float fmin, float fmax,
                                    float fstep) {
  if (!ofdm->acq_fft_en) return false;
  int Ncorr = Nrx - Npsam + 1;
  if (Ncorr <= 0) return false;

  /* Only worth it when the brute-force grid is big; the fine stage is not. */
  int nfreq = (int)floorf((fmax - fmin) / fstep) + 1;
  int nt = (Ncorr + tstep - 1) / tstep;
  if ((long)nfreq * nt < OFDM_ACQ_FFT_MIN_DOTS) return false;

  int nfft;
  if (!acq_fft_len(ofdm, Nrx, fstep, &nfft)) return false;
  if (!acq_fft_prepare(ofdm, nfft)) return false;

  /* kiss_fft_cpx and fftwf_complex are both two floats; the buffers are
   * filled through kiss_fft_cpx * in either build. */
  kiss_fft_cpx *a = (kiss_fft_cpx *)ofdm->acq_buf;
  kiss_fft_cpx *A = a + nfft;
  kiss_fft_cpx *b = A + nfft;
  kiss_fft_cpx *B = b + nfft;
  kiss_fft_cpx *C = B + nfft;
  kiss_fft_cpx *c = C + nfft;

  memset(a, 0, sizeof(kiss_fft_cpx) * nfft);
  memset(b, 0, sizeof(kiss_fft_cpx) * nfft);
  for (int i = 0; i < Nrx; i++) {
    a[i].r = crealf(rx[i]);
    a[i].i = cimagf(rx[i]);
  }
  for (int i = 0; i < Npsam; i++) {
    b[i].r = crealf(known_samples[i]);
    b[i].i = cimagf(known_samples[i]);
  }
  acq_fft_forward_rx(ofdm);
  acq_fft_forward_template(ofdm, B);

  float max_corr_sq = 0.0f;
  *t_est = 0;
  *foff_est = 0.0f;

  for (float afcoarse = fmin; afcoarse <= fmax; afcoarse += fstep) {
    int k0 = (int)lrint((double)nfft * (double)afcoarse / (double)ofdm->fs);
    /* C = FFT(rx) * conj(FFT(known) rotated by k0) */
    ofdm_acq_rotate_mul(&A[0].r, &B[0].r, &C[0].r, nfft, k0);
#ifdef HAVE_FFTW3F
    fftwf_execute((fftwf_plan)ofdm->acq_inv);
#else
    kiss_fft((kiss_fft_cfg)ofdm->acq_inv, C, c);
#endif

    /* Compare on magnitude SQUARED: monotonic in |corr|, so the argmax is the
     * same one the brute-force loop finds, without a sqrt per candidate. */
    for (int t = 0; t < Ncorr; t += tstep) {
      float re = c[t].r, im = c[t].i;
      float m2 = re * re + im * im;
      if (m2 > max_corr_sq) {
        max_corr_sq = m2;
        *t_est = t;
        *foff_est = afcoarse;
      }
    }
  }

  /* kiss_fft's inverse is unnormalised; undo the 1/N here, once. */
  *mx_out = sqrtf(max_corr_sq) / (float)nfft;
  return true;
}

static float acq_timing_mx_from_corr(const complex float *known,
                                     const complex float *rx, int t_est,
                                     int Npsam, float mx_fft) {
  float mag1 = 0, mag2 = 0;
  for (int i = 0; i < Npsam; i++) {
    mag1 += cabsf(known[i] * conjf(known[i]));
    mag2 += cabsf(rx[i + t_est] * conjf(rx[i + t_est]));
  }
  return mx_fft * mx_fft / (mag1 * mag2 + 1E-12);
}

/* Joint estimation of timing and freq used for burst data acquisition */

static float est_timing_and_freq(struct OFDM *ofdm, int *t_est, float *foff_est,
                                 complex float *rx, int Nrx,
                                 complex float *known_samples, int Npsam,
                                 int tstep, float fmin, float fmax,
                                 float fstep) {
  /* Same search by FFT when the grid is big enough to pay for the transforms
   * and an exact-bin length exists; identical (t_est, foff_est, timing_mx).
   * Falls through to the direct loop below otherwise.  When acq_fold_en is
   * active, burst acquisition runs acq_fold_search_burst() for the coarse
   * stage and calls this function only for the fine stage. */
  {
    float mx_fft;
    if (est_timing_and_freq_fft(ofdm, t_est, foff_est, &mx_fft, rx, Nrx,
                                known_samples, Npsam, tstep, fmin, fmax,
                                fstep)) {
      return acq_timing_mx_from_corr(known_samples, rx, *t_est, Npsam, mx_fft);
    }
  }

  int Ncorr = Nrx - Npsam + 1;
  float max_corr = 0;
  *t_est = 0;
  *foff_est = 0.0;
  for (float afcoarse = fmin; afcoarse <= fmax; afcoarse += fstep) {
    float w = TAU * afcoarse / ofdm->fs;
    complex float mvec[Npsam];
    for (int i = 0; i < Npsam; i++) {
      complex float ph = cmplx(w * i);
      mvec[i] = conjf(known_samples[i] * ph);
    }
    for (int t = 0; t < Ncorr; t += tstep) {
      complex float corr = ofdm_complex_dot_product(&rx[t], mvec, Npsam);

      if (cabsf(corr) > max_corr) {
        max_corr = cabsf(corr);
        *t_est = t;
        *foff_est = afcoarse;
      }
    }
  }

  /* obtain normalised real number for timing_mx */
  float timing_mx =
      acq_timing_mx_from_corr(known_samples, rx, *t_est, Npsam, max_corr);
  if (ofdm->verbose > 2) {
    fprintf(stderr, "  t_est: %4d timing:mx: %f foff_est: %f\n", *t_est,
            (double)timing_mx, (double)*foff_est);
  }

  return timing_mx;
}

static void acq_fine_stage(struct OFDM *ofdm, complex float *rx, int n,
                           complex float *known_sequence, int tstep,
                           float fstep, int *ct_est, float *foff_est,
                           float *timing_mx) {
  float fine_hz = (ofdm->freq_search_fine > 0.0f) ? ofdm->freq_search_fine
                                                   : ceilf(fstep / 2.0);
  float fmin = *foff_est - fine_hz;
  float fmax = *foff_est + fine_hz;
  int fine_st = n + *ct_est - tstep / 2.0;
  *timing_mx = est_timing_and_freq(
      ofdm, ct_est, foff_est, &rx[fine_st], ofdm->samplesperframe + tstep,
      known_sequence, ofdm->samplesperframe, 1, fmin, fmax, 1.0);

  // refer ct_est to nominal start of frame rx[n]
  *ct_est += fine_st - n;
}

/* Two stage burst mode acquisition  */

static void burst_acquisition_detector(struct OFDM *ofdm, complex float *rx,
                                       int n, complex float *known_sequence,
                                       int *ct_est, float *foff_est,
                                       float *timing_mx) {
  float fmin, fmax, fstep;
  int tstep;

  // initial search over coarse grid
  tstep = OFDM_ACQ_COARSE_TSTEP;
  fstep = ofdm->freq_search_step;
  fmin = ofdm->fmin;
  fmax = ofdm->fmax;
  *timing_mx = est_timing_and_freq(
      ofdm, ct_est, foff_est, &rx[n], 2 * ofdm->samplesperframe, known_sequence,
      ofdm->samplesperframe, tstep, fmin, fmax, fstep);

  // refine estimate over finer grid
  acq_fine_stage(ofdm, rx, n, known_sequence, tstep, fstep, ct_est, foff_est,
                 timing_mx);
}

/* ---- Folded-spectrum burst acquisition search -------------------------
 *
 * With postamble detection on, the stock FFT search performs the coarse
 * cross-correlation separately for preamble and postamble even though:
 *  - tx_preamble and tx_postamble do not change after ofdm_create;
 *  - both passes transform the identical receive window &rxbuf[st];
 *  - the coarse scan only reads every tstep-th lag, and by the DFT decimation
 *    identity the decimated inverse transform equals the inverse transform of
 *    length N / tstep applied to the spectrum folded across tstep blocks of
 *    length N / tstep.
 *
 * With H hypotheses and N = nfft, stock performs four N-point forward
 * transforms and 2H N-point inverse transforms per search.  A warm fold
 * performs one N-point forward transform and 2H inverse transforms of length
 * N / tstep; each template cache miss adds one N-point forward transform.
 * For example, fmin = -50 Hz, fmax = 50 Hz and fstep = 5 Hz give H = 21;
 * at fs = 8000 Hz the stock receive window gives N = 3200, and tstep = 4
 * gives 800-point folded inverse transforms.
 *
 * The fold folds the frequency-shifted product without modulo divisions and
 * then runs the shared fine stage acq_fine_stage().  Folding additions and the
 * shorter inverse transforms evaluate the same sampled correlation in a
 * different floating-point order from stock.  Near-equal candidates can thus
 * resolve differently despite the unchanged timing lags, frequency order and
 * strict > rule.  This arithmetic difference is why the switch is off by
 * default; when disabled or when any precondition fails, stock runs unchanged. */


static bool acq_fold_prepare(struct OFDM *ofdm, int nfft, int tstep) {
  if (ofdm->acq_fold_nfft == nfft && ofdm->acq_fold_tstep == tstep &&
      ofdm->acq_fold_inv && ofdm->acq_fold_buf) {
    return true;
  }

  int nfft_dec = nfft / tstep;
  size_t inv_bytes = 0;
  (void)kiss_fft_alloc(nfft_dec, 1, NULL, &inv_bytes);
  size_t buf_bytes =
      sizeof(kiss_fft_cpx) * (size_t)(2 * nfft + 2 * nfft_dec);
  kiss_fft_cfg inv_dec = NULL;
  kiss_fft_cpx *fold_buf = NULL;
  if (acq_fold_test_alloc_ok(ofdm))
    inv_dec = kiss_fft_alloc(nfft_dec, 1, NULL, NULL);
  if (inv_dec && acq_fold_test_alloc_ok(ofdm))
    fold_buf = (kiss_fft_cpx *)MALLOC(buf_bytes);
  if (!inv_dec || !fold_buf) {
    if (inv_dec) KISS_FFT_FREE(inv_dec);
    if (fold_buf) FREE(fold_buf);
    return false;
  }

  void *inv_fftw = NULL;
#ifdef HAVE_FFTW3F
  /* The fold's inverse runs on fixed arrays (C_fold, c_dec in fold_buf): plan on those.
   * UNALIGNED, as MALLOC does not promise FFTW's alignment.  ESTIMATE for the
   * same reasons as the stock plans.  A failure leaves kiss_fft in use. */
  if (acq_fold_test_alloc_ok(ofdm)) {
    kiss_fft_cpx *Cf = fold_buf + 2 * (size_t)nfft, *cd = Cf + nfft_dec;
    pthread_mutex_lock(&acq_plan_lock);
    inv_fftw = fftwf_plan_dft_1d(nfft_dec, (fftwf_complex *)Cf, (fftwf_complex *)cd,
                                 FFTW_BACKWARD, FFTW_ESTIMATE | FFTW_UNALIGNED);
    pthread_mutex_unlock(&acq_plan_lock);
  }
#endif
#ifdef HAVE_FFTW3F
  if (ofdm->acq_fold_inv_fftw) {
    pthread_mutex_lock(&acq_plan_lock);
    fftwf_destroy_plan((fftwf_plan)ofdm->acq_fold_inv_fftw);
    pthread_mutex_unlock(&acq_plan_lock);
  }
#endif
  ofdm->acq_fold_inv_fftw = inv_fftw;
  if (ofdm->acq_fold_inv) KISS_FFT_FREE(ofdm->acq_fold_inv);
  if (ofdm->acq_fold_buf) FREE(ofdm->acq_fold_buf);
  ofdm->acq_fold_inv = inv_dec;
  ofdm->acq_fold_buf = fold_buf;
  ofdm->acq_fold_nfft = nfft;
  ofdm->acq_fold_tstep = tstep;
  ofdm->acq_fold_inv_bytes = inv_bytes;
  ofdm->acq_fold_buf_bytes = buf_bytes;
  ofdm->acq_cache_pre.valid = false;
  ofdm->acq_cache_post.valid = false;
  return true;
}

static bool acq_fold_grid_prepare(struct OFDM *ofdm, int *nfft_out) {
  if (ofdm == NULL) return false;
  /* Do not test data_mode == "burst" here: the setter is called right after
   * the instance is opened, before freedv_set_frames_per_burst() sets
   * data_mode = "burst" and postambledetectoren.  The folded search itself is
   * only reached in burst mode via ofdm_sync_search_burst(). */
  if (!ofdm->acq_fft_en) return false;
  if (ofdm->tx_preamble == NULL) return false;
  if (ofdm->postambledetectoren && ofdm->tx_postamble == NULL) return false;

  const int tstep = OFDM_ACQ_COARSE_TSTEP;
  const float fstep = ofdm->freq_search_step;
  const float fmin = ofdm->fmin;
  const float fmax = ofdm->fmax;
  const int Nrx = 2 * ofdm->samplesperframe;
  const int Npsam = ofdm->samplesperframe;
  const int Ncorr = Nrx - Npsam + 1;
  if (Ncorr <= 0 || tstep <= 0 || fstep <= 0.0f || fmax < fmin) return false;

  int nfreq = (int)floorf((fmax - fmin) / fstep) + 1;
  int nt = (Ncorr + tstep - 1) / tstep;
  if ((int64_t)nfreq * (int64_t)nt < OFDM_ACQ_FFT_MIN_DOTS) return false;

  int nfft = 0;
  if (!acq_fft_len(ofdm, Nrx, fstep, &nfft)) return false;
  if (nfft <= 0 || (nfft % tstep) != 0) return false;

  int hyp_guard = 0;
  for (float afcoarse = fmin; afcoarse <= fmax; afcoarse += fstep) {
    if (++hyp_guard > 100000) return false;
    /* Every hypothesis must land on an integer transform bin: otherwise
     * rounding can map two hypotheses onto one bin where they tie exactly,
     * and the winner then depends on the compiler's floating-point
     * evaluation. */
    double kx = (double)nfft * (double)afcoarse / (double)ofdm->fs;
    if (!(fabs(kx - nearbyint(kx)) <= 1e-3)) return false;
    int64_t k0 = llrint((double)nfft * (double)afcoarse / (double)ofdm->fs);
    if (k0 <= -(int64_t)nfft || k0 >= (int64_t)nfft) return false;
  }

  if (!acq_fold_prepare(ofdm, nfft, tstep)) return false;

  if (nfft_out != NULL) *nfft_out = nfft;
  return true;
}

static bool acq_fold_prepare_search(struct OFDM *ofdm, int *nfft_out) {
  int nfft = 0;
  if (!acq_fold_grid_prepare(ofdm, &nfft)) return false;

  int prev_acq_nfft = ofdm->acq_nfft;
  if (!acq_fft_prepare_inner(ofdm, nfft, true)) return false;
  if (prev_acq_nfft != nfft) {
    ofdm->acq_cache_pre.valid = false;
    ofdm->acq_cache_post.valid = false;
  }

  if (nfft_out != NULL) *nfft_out = nfft;
  return true;
}

static void acq_fold_ensure_template(struct OFDM *ofdm,
                                     struct ofdm_acq_cache *cache,
                                     kiss_fft_cpx *B_dst,
                                     const COMP *known_samples,
                                     int Npsam, int nfft) {
  /* The templates are immutable after ofdm_create(), so their address, sample
   * count and the transform length identify the cached spectrum.  Any code
   * that regenerates one must clear both caches' valid flags first. */
  if (cache->valid && cache->src == (const void *)known_samples &&
      cache->npsam == Npsam && cache->nfft == nfft) {
    return;
  }

  kiss_fft_cpx *b = (kiss_fft_cpx *)ofdm->acq_buf + 2 * nfft;
  memset(b, 0, sizeof(kiss_fft_cpx) * (size_t)nfft);
  for (int i = 0; i < Npsam; i++) {
    b[i].r = known_samples[i].real;
    b[i].i = known_samples[i].imag;
  }
  acq_fft_forward_template(ofdm, B_dst);

  cache->src = (const void *)known_samples;
  cache->npsam = Npsam;
  cache->nfft = nfft;
  cache->valid = true;
}

/* Reference form of the fold's product, one block at a time: C starts at zero
 * and each of the tstep blocks is added in turn.  Kept for tstep above the
 * fast path's limit (the modes use 4). */
static void acq_fold_product_ref(const float *A, const float *B, float *C,
                                 int nfft, int nfft_dec, int tstep, int ks) {
  memset(C, 0, sizeof(float) * 2 * (size_t)nfft_dec);
  for (int r = 0; r < tstep; r++) {
    const float *Ab = A + 2 * (size_t)r * (size_t)nfft_dec;
    int rem = nfft - ks;
    for (int j = 0; j < nfft_dec; j++) {
      int bj = (j < rem) ? ks + j : j - rem;
      float br = B[2 * bj], bi = B[2 * bj + 1];
      C[2 * j] += Ab[2 * j] * br + Ab[2 * j + 1] * bi;
      C[2 * j + 1] += Ab[2 * j + 1] * br - Ab[2 * j] * bi;
    }
    ks += nfft_dec;
    if (ks >= nfft) ks -= nfft;
  }
}

#define ACQ_FOLD_MAX_BLOCKS 8

/* All blocks at once.  For each bin j the tstep products are added in block
 * order into registers and stored once, instead of read-modified-written
 * tstep times as the block-at-a-time loop does.  Each bin therefore sees the
 * same additions in the same order, starting from +0, so the result is bit
 * for bit what the block-at-a-time loop gives wherever each operation is
 * rounded to float and not fused (not on i386's x87 unit, and not where the
 * compiler fuses multiply-adds: there the two can differ in the last place,
 * and tests/modem/test_acq_fold_product.c allows for it).  A block's template index runs
 * ks + j until it wraps at rem, then j - rem, so the bins are cut at the
 * blocks' wrap points and each stretch reads every block at a fixed offset. */
static inline __attribute__((always_inline)) void acq_fold_product_all(
    const float *restrict A, const float *restrict B, float *restrict C,
    int nfft, int nfft_dec, const int R, int ks0) {
  int ks[ACQ_FOLD_MAX_BLOCKS], rem[ACQ_FOLD_MAX_BLOCKS];
  int cut[ACQ_FOLD_MAX_BLOCKS + 2], ncut = 0, k = ks0;
  cut[ncut++] = 0;
  for (int r = 0; r < R; r++) {
    ks[r] = k;
    rem[r] = nfft - k;
    if (rem[r] > 0 && rem[r] < nfft_dec) cut[ncut++] = rem[r];
    k += nfft_dec;
    if (k >= nfft) k -= nfft;
  }
  cut[ncut++] = nfft_dec;
  for (int a = 1; a < ncut; a++) { /* sort the cut points */
    int v = cut[a], b = a - 1;
    while (b >= 0 && cut[b] > v) { cut[b + 1] = cut[b]; b--; }
    cut[b + 1] = v;
  }
  for (int c = 0; c + 1 < ncut; c++) {
    int s = cut[c], e = cut[c + 1];
    if (s == e) continue;
    int off[ACQ_FOLD_MAX_BLOCKS];
    for (int r = 0; r < R; r++) off[r] = (s < rem[r]) ? ks[r] : -rem[r];
    for (int j = s; j < e; j++) {
      float cr = 0.0f, ci = 0.0f;
      for (int r = 0; r < R; r++) {
        float ar = A[2 * ((size_t)r * (size_t)nfft_dec + (size_t)j)];
        float ai = A[2 * ((size_t)r * (size_t)nfft_dec + (size_t)j) + 1];
        float br = B[2 * (off[r] + j)], bi = B[2 * (off[r] + j) + 1];
        cr += ar * br + ai * bi;
        ci += ai * br - ar * bi;
      }
      C[2 * j] = cr;
      C[2 * j + 1] = ci;
    }
  }
}

/* tstep 4, the case every mode uses.  Of the four blocks, at most one has its
 * template index wrap inside [0, nfft_dec) (nfft == 4 * nfft_dec, the blocks
 * start nfft_dec apart), at bin c, so the bins fall in two stretches and in
 * each of them every block reads at a fixed offset.  Written out with separate
 * restrict pointers for the four blocks and their template reads, the compiler
 * can vectorise it; the table-driven loop above it is not vectorised on x86-64
 * (it was twice as slow there as the original loop).  Per bin the four products
 * are added in block order starting from +0, as in the original loop (the same
 * caveat on x87 and fused arithmetic as above). */
static inline __attribute__((always_inline)) void acq_fold_run4(
    const float *restrict a0, const float *restrict a1, const float *restrict a2,
    const float *restrict a3, const float *restrict b0, const float *restrict b1,
    const float *restrict b2, const float *restrict b3, float *restrict c, int cnt) {
  for (int j = 0; j < cnt; j++) {
    float cr = 0.0f, ci = 0.0f;
    cr += a0[2 * j] * b0[2 * j] + a0[2 * j + 1] * b0[2 * j + 1];
    ci += a0[2 * j + 1] * b0[2 * j] - a0[2 * j] * b0[2 * j + 1];
    cr += a1[2 * j] * b1[2 * j] + a1[2 * j + 1] * b1[2 * j + 1];
    ci += a1[2 * j + 1] * b1[2 * j] - a1[2 * j] * b1[2 * j + 1];
    cr += a2[2 * j] * b2[2 * j] + a2[2 * j + 1] * b2[2 * j + 1];
    ci += a2[2 * j + 1] * b2[2 * j] - a2[2 * j] * b2[2 * j + 1];
    cr += a3[2 * j] * b3[2 * j] + a3[2 * j + 1] * b3[2 * j + 1];
    ci += a3[2 * j + 1] * b3[2 * j] - a3[2 * j] * b3[2 * j + 1];
    c[2 * j] = cr;
    c[2 * j + 1] = ci;
  }
}

static void acq_fold_product_4(const float *A, const float *B, float *C,
                               int nfft, int n, int ks0) {
  int ks[4], wrap = -1, cut = n;
  for (int r = 0, k = ks0; r < 4; r++) {
    ks[r] = k;
    if (nfft - k < n) { wrap = r; cut = nfft - k; }
    k += n;
    if (k >= nfft) k -= nfft;
  }
  const size_t N = (size_t)n;
  /* bins [0, cut): block r reads B[ks[r] + j] */
  acq_fold_run4(A, A + 2 * N, A + 4 * N, A + 6 * N, B + 2 * (size_t)ks[0],
                B + 2 * (size_t)ks[1], B + 2 * (size_t)ks[2], B + 2 * (size_t)ks[3], C, cut);
  if (cut < n) {
    /* bins [cut, n): the wrapping block reads B[j - cut], the others go on */
    const size_t c0 = (size_t)cut;
    const float *b[4];
    for (int r = 0; r < 4; r++)
      b[r] = (r == wrap) ? B : B + 2 * ((size_t)ks[r] + c0);
    acq_fold_run4(A + 2 * c0, A + 2 * (N + c0), A + 2 * (2 * N + c0), A + 2 * (3 * N + c0),
                  b[0], b[1], b[2], b[3], C + 2 * c0, n - cut);
  }
}

/* One frequency hypothesis of the folded search: C[j] = sum over the tstep
 * blocks r of A[r * nfft_dec + j] * conj(B[(j + r * nfft_dec - k0) mod nfft]),
 * for j < nfft_dec, over interleaved (re, im) floats.  Needs |k0| < nfft,
 * nfft == tstep * nfft_dec and no overlap between A, B and C.  Exposed for
 * tests/modem/test_acq_fold_product.c. */
void ofdm_acq_fold_product(const float *A, const float *B, float *C, int nfft,
                           int nfft_dec, int tstep, int k0) {
  int ks = -k0;
  if (ks < 0) ks += nfft;
  if (tstep == 4 && nfft == 4 * nfft_dec)
    acq_fold_product_4(A, B, C, nfft, nfft_dec, ks);
  else if (tstep >= 1 && tstep <= ACQ_FOLD_MAX_BLOCKS)
    acq_fold_product_all(A, B, C, nfft, nfft_dec, tstep, ks);
  else
    acq_fold_product_ref(A, B, C, nfft, nfft_dec, tstep, ks);
}

static float acq_fold_coarse_one(struct OFDM *ofdm, int *t_est, float *foff_est,
                                 const complex float *rx, int Nrx,
                                 const complex float *known_samples, int Npsam,
                                 const kiss_fft_cpx *A, const kiss_fft_cpx *B,
                                 kiss_fft_cpx *C_fold, kiss_fft_cpx *c_dec,
                                 int nfft, int tstep, float fmin, float fmax,
                                 float fstep) {
  int Ncorr = Nrx - Npsam + 1;
  int nfft_dec = nfft / tstep;
  float max_corr_sq = 0.0f;
  *t_est = 0;
  *foff_est = 0.0f;

  for (float afcoarse = fmin; afcoarse <= fmax; afcoarse += fstep) {
    int k0 = (int)llrint((double)nfft * (double)afcoarse / (double)ofdm->fs);
    ofdm_acq_fold_product(&A[0].r, &B[0].r, &C_fold[0].r, nfft, nfft_dec, tstep, k0);

#ifdef HAVE_FFTW3F
    if (ofdm->acq_fold_inv_fftw)
      fftwf_execute_dft((fftwf_plan)ofdm->acq_fold_inv_fftw, (fftwf_complex *)C_fold, (fftwf_complex *)c_dec);
    else
#endif
    kiss_fft((kiss_fft_cfg)ofdm->acq_fold_inv, C_fold, c_dec);

    for (int u = 0, t = 0; t < Ncorr; u++, t += tstep) {
      float re = c_dec[u].r, im = c_dec[u].i;
      float m2 = re * re + im * im;
      if (m2 > max_corr_sq) {
        max_corr_sq = m2;
        *t_est = t;
        *foff_est = afcoarse;
      }
    }
  }

  /* kiss_fft's inverse is unnormalised; the folded sum retains the full nfft
   * scale factor. */
  float mx_fft = sqrtf(max_corr_sq) / (float)nfft;
  return acq_timing_mx_from_corr(known_samples, rx, *t_est, Npsam, mx_fft);
}

static bool acq_fold_search_burst(struct OFDM *ofdm, int st, int *pre_ct_out,
                                  float *pre_foff_out, float *pre_mx_out,
                                  int *post_ct_out, float *post_foff_out,
                                  float *post_mx_out) {
  int nfft = 0;
  if (!acq_fold_prepare_search(ofdm, &nfft)) {
    ofdm->acq_fold_declined++;
    return false;
  }

  const int tstep = OFDM_ACQ_COARSE_TSTEP;
  const float fstep = ofdm->freq_search_step;
  const float fmin = ofdm->fmin;
  const float fmax = ofdm->fmax;
  const int Nrx = 2 * ofdm->samplesperframe;
  const int Npsam = ofdm->samplesperframe;
  int nfft_dec = nfft / tstep;
  kiss_fft_cpx *B_pre = (kiss_fft_cpx *)ofdm->acq_fold_buf;
  kiss_fft_cpx *B_post = B_pre + nfft;
  kiss_fft_cpx *C_fold = B_post + nfft;
  kiss_fft_cpx *c_dec = C_fold + nfft_dec;

  acq_fold_ensure_template(ofdm, &ofdm->acq_cache_pre, B_pre,
                           ofdm->tx_preamble, Npsam, nfft);
  if (ofdm->postambledetectoren) {
    acq_fold_ensure_template(ofdm, &ofdm->acq_cache_post, B_post,
                             ofdm->tx_postamble, Npsam, nfft);
  }

  /* Transform &rxbuf[st] once for this search call and pass A down strictly as
   * a local pointer.  A is never persisted in struct OFDM or reused across
   * calls: reading a stale receive-window spectrum after rxbuf shifts or
   * unsyncs would be a silent receive bug. */
  kiss_fft_cpx *a = (kiss_fft_cpx *)ofdm->acq_buf;
  kiss_fft_cpx *A = a + nfft;
  memset(a, 0, sizeof(kiss_fft_cpx) * (size_t)nfft);
  const complex float *rx_win = &ofdm->rxbuf[st];
  for (int i = 0; i < Nrx; i++) {
    a[i].r = crealf(rx_win[i]);
    a[i].i = cimagf(rx_win[i]);
  }
  acq_fft_forward_rx(ofdm);

  int pre_ct = 0;
  float pre_foff = 0.0f;
  float pre_mx = acq_fold_coarse_one(
      ofdm, &pre_ct, &pre_foff, rx_win, Nrx,
      (const complex float *)ofdm->tx_preamble, Npsam, A, B_pre, C_fold, c_dec,
      nfft, tstep, fmin, fmax, fstep);

  int post_ct = 0;
  float post_foff = 0.0f;
  float post_mx = 0.0f;
  if (ofdm->postambledetectoren) {
    post_mx = acq_fold_coarse_one(
        ofdm, &post_ct, &post_foff, rx_win, Nrx,
        (const complex float *)ofdm->tx_postamble, Npsam, A, B_post, C_fold,
        c_dec, nfft, tstep, fmin, fmax, fstep);
  }

  ofdm->acq_fold_coarse_t[0] = pre_ct;
  ofdm->acq_fold_coarse_f[0] = pre_foff;
  ofdm->acq_fold_coarse_mx[0] = pre_mx;
  if (ofdm->postambledetectoren) {
    ofdm->acq_fold_coarse_t[1] = post_ct;
    ofdm->acq_fold_coarse_f[1] = post_foff;
    ofdm->acq_fold_coarse_mx[1] = post_mx;
  } else {
    ofdm->acq_fold_coarse_t[1] = 0;
    ofdm->acq_fold_coarse_f[1] = 0.0f;
    ofdm->acq_fold_coarse_mx[1] = 0.0f;
  }

  acq_fine_stage(ofdm, ofdm->rxbuf, st, (complex float *)ofdm->tx_preamble,
                 tstep, fstep, &pre_ct, &pre_foff, &pre_mx);
  if (ofdm->postambledetectoren) {
    acq_fine_stage(ofdm, ofdm->rxbuf, st, (complex float *)ofdm->tx_postamble,
                   tstep, fstep, &post_ct, &post_foff, &post_mx);
  }

  *pre_ct_out = pre_ct;
  *pre_foff_out = pre_foff;
  *pre_mx_out = pre_mx;
  *post_ct_out = post_ct;
  *post_foff_out = post_foff;
  *post_mx_out = post_mx;
  ofdm->acq_fold_used++;
  return true;
}

static int ofdm_sync_search_burst(struct OFDM *ofdm) {
  int st = ofdm->rxbufst + ofdm->m + ofdm->ncp + ofdm->samplesperframe;
  char *pre_post = "";

  int pre_ct_est;
  float pre_foff_est, pre_timing_mx;
  int post_ct_est;
  float post_foff_est, post_timing_mx;
  if (!(ofdm->acq_fold_en &&
        acq_fold_search_burst(ofdm, st, &pre_ct_est, &pre_foff_est,
                              &pre_timing_mx, &post_ct_est, &post_foff_est,
                              &post_timing_mx))) {
    burst_acquisition_detector(ofdm, ofdm->rxbuf, st,
                               (complex float *)ofdm->tx_preamble, &pre_ct_est,
                               &pre_foff_est, &pre_timing_mx);

    if (ofdm->postambledetectoren)
      burst_acquisition_detector(ofdm, ofdm->rxbuf, st,
                                 (complex float *)ofdm->tx_postamble,
                                 &post_ct_est, &post_foff_est, &post_timing_mx);
  }

  int ct_est;
  float foff_est, timing_mx;
  if (!ofdm->postambledetectoren || (pre_timing_mx > post_timing_mx)) {
    timing_mx = pre_timing_mx;
    ct_est = pre_ct_est;
    foff_est = pre_foff_est;
    pre_post = "pre";
  } else {
    timing_mx = post_timing_mx;
    ct_est = post_ct_est;
    foff_est = post_foff_est;
    pre_post = "post";
  }

  int timing_valid = timing_mx > ofdm->timing_mx_thresh;
  if (timing_valid) {
    ofdm->packet_count = 0;
    if (!strcmp(pre_post, "post")) {
      // A postamble backs up by one packet, not by the full burst.
      if (ofdm->packetsperburst > 1)
        ofdm->packet_count = ofdm->packetsperburst - 1;
      ofdm->post++;
      // we won't be need any new samples for a while ....
      ofdm->nin = 0;
      // backup to first modem frame in packet
      ofdm->rxbufst -= ofdm->np * ofdm->samplesperframe;
      ofdm->rxbufst += ct_est;
    } else {
      ofdm->pre++;
      // ct_est is start of preamble, so advance past that to start of first
      // modem frame
      ofdm->nin = ofdm->samplesperframe + ct_est - 1;
    }
  } else
    ofdm->nin = ofdm->samplesperframe;

  ofdm->ct_est = ct_est;
  ofdm->foff_est_hz = foff_est;
  ofdm->timing_mx = timing_mx;
  ofdm->timing_valid = timing_valid;

  if (ofdm->verbose > 1) {
    fprintf(stderr,
            "  ct_est: %4d nin: %4d mx: %3.2f foff_est: % 5.1f timing_valid: "
            "%d %4s\n",
            ct_est, ofdm->nin, (double)timing_mx, (double)foff_est,
            timing_valid, pre_post);
  }

  return ofdm->timing_valid;
}

/*
 * Attempts to find coarse sync parameters for modem initial sync (streaming
 * mode)
 */
static int ofdm_sync_search_stream(struct OFDM *ofdm) {
  int act_est, afcoarse;

  /* Attempt coarse timing estimate (i.e. detect start of frame) at a range of
   * frequency offsets */

  int st = ofdm->rxbufst + ofdm->samplesperframe + ofdm->samplespersymbol;
  int en = st + 2 * ofdm->samplesperframe + ofdm->samplespersymbol;

  int fcoarse = 0;
  float atiming_mx, timing_mx = 0.0f;
  int ct_est = 0;
  int atiming_valid, timing_valid = 0;

  PROFILE_VAR(timing_start);
  PROFILE_SAMPLE(timing_start);

  for (afcoarse = -40; afcoarse <= 40; afcoarse += 40) {
    act_est = est_timing(ofdm, &ofdm->rxbuf[st], (en - st), afcoarse,
                         &atiming_mx, &atiming_valid, 2, NULL);

    if (atiming_mx > timing_mx) {
      ct_est = act_est;
      timing_mx = atiming_mx;
      fcoarse = afcoarse;
      timing_valid = atiming_valid;
    }
  }

  PROFILE_SAMPLE_AND_LOG2(timing_start, "  timing");

  /* refine freq est within -/+ 20 Hz window */

  PROFILE_VAR(freq_start);
  PROFILE_SAMPLE(freq_start);

  ofdm->coarse_foff_est_hz =
      est_freq_offset_pilot_corr(ofdm, &ofdm->rxbuf[st], ct_est, fcoarse);
  ofdm->coarse_foff_est_hz += fcoarse;

  PROFILE_SAMPLE_AND_LOG2(freq_start, "  freq");

  if (ofdm->verbose > 1) {
    fprintf(
        stderr,
        "    ct_est: %4d foff_est: %4.1f timing_valid: %d timing_mx: %5.4f\n",
        ct_est, (double)ofdm->coarse_foff_est_hz, timing_valid,
        (double)timing_mx);
  }

  ofdm->timing_valid = timing_valid;
  if (ofdm->timing_valid != 0) {
    /* potential candidate found .... */

    /* calculate number of samples we need on next buffer to get into sync */

    ofdm->nin = ct_est;

    /* reset modem states */

    ofdm->sample_point = ofdm->timing_est = 0;
    ofdm->foff_est_hz = ofdm->coarse_foff_est_hz;
    ofdm->timing_mx = timing_mx;
  } else {
    ofdm->nin = ofdm->samplesperframe;
  }

  ofdm->timing_mx = timing_mx;

  return ofdm->timing_valid;
}

static int ofdm_sync_search_core(struct OFDM *ofdm) {
  if (ofdm->rx_bpf_en) {
    assert(ofdm->rx_bpf != NULL);
    complex float *rxbuf_in = &ofdm->rxbuf[(ofdm->nrxbuf - ofdm->nin)];
    quisk_ccfFilter(rxbuf_in, rxbuf_in, ofdm->nin, ofdm->rx_bpf);
  }
  if (!strcmp(ofdm->data_mode, "burst"))
    return ofdm_sync_search_burst(ofdm);
  else
    return ofdm_sync_search_stream(ofdm);
}

/*
 * ------------------------------------------
 * ofdm_demod - Demodulates one frame of bits
 * ------------------------------------------
 */

/*
 * This wrapper accepts an array of COMPs as input
 */
void ofdm_demod(struct OFDM *ofdm, int *rx_bits, COMP *rxbuf_in) {
  complex float *rx =
      (complex float *)&rxbuf_in[0];  // complex has same memory layout
  int i, j;

  /* shift the buffer left based on nin */
  for (i = 0, j = ofdm->nin; i < (ofdm->nrxbuf - ofdm->nin); i++, j++) {
    ofdm->rxbuf[i] = ofdm->rxbuf[j];
  }

  /* insert latest input samples onto tail of rxbuf */
  for (j = 0, i = (ofdm->nrxbuf - ofdm->nin); i < ofdm->nrxbuf; j++, i++) {
    ofdm->rxbuf[i] = rx[j];
  }

  ofdm_demod_core(ofdm, rx_bits);
}

/*
 * This is a wrapper with a real short interface to minimise allocated memory.
 * This works with ofdm_demod and freedv_api. Gain is not used here.
 */
void ofdm_demod_shorts(struct OFDM *ofdm, int *rx_bits, short *rxbuf_in,
                       float gain) {
  int i, j;

  /* shift the buffer left based on nin */

  for (i = 0, j = ofdm->nin; i < (ofdm->nrxbuf - ofdm->nin); i++, j++) {
    ofdm->rxbuf[i] = ofdm->rxbuf[j];
  }

  /* insert latest input samples onto tail of rxbuf */
  for (j = 0, i = (ofdm->nrxbuf - ofdm->nin); i < ofdm->nrxbuf; j++, i++) {
    ofdm->rxbuf[i] = ((float)rxbuf_in[j] / 32767.0f);
  }

  ofdm_demod_core(ofdm, rx_bits);
}

/* Power versus delay for one row of nc pilots. Zero-padding by two
 * lets us interpolate the peak even when it falls between delay bins. */
static void pilot_power(kiss_fft_cfg ifft, int nc, const complex float *row,
                        float *power) {
  kiss_fft_cpx in[2 * nc], out[2 * nc];
  memset(in, 0, sizeof(in));
  for (int i = 0; i < nc; i++) {
    in[i].r = crealf(row[i + 1]);
    in[i].i = cimagf(row[i + 1]);
  }
  kiss_fft(ifft, in, out);
  for (int i = 0; i < 2 * nc; i++)
    power[i] += out[i].r * out[i].r + out[i].i * out[i].i;
}

/* The first peak in a close pair is pulled towards (or away from)
 * the second one. Refit the two phase ramps together. At each step
 * solve the 2-by-2 complex normal equations for both rows. Their
 * residual gives a common, bounded delay correction for each path. */
static bool pilot_pair(int nc, complex float first, complex float second,
                       complex float *a, complex float *b,
                       complex float *ha, complex float *hb) {
  complex float step[2] = {first, second};
  complex float va[nc], vb[nc];
  for (int i = 0; i < nc; i++) {
    va[i] = a[i + 1] + ha[i + 1];
    vb[i] = b[i + 1] + hb[i + 1];
  }
  for (int pass = 0; pass <= 2; pass++) {
    complex float s[2] = {0}, t[2] = {0}, cross = 0, u = 1, v = 1;
    for (int i = 0; i < nc; i++) {
      s[0] += va[i] * u;
      t[0] += vb[i] * u;
      s[1] += va[i] * v;
      t[1] += vb[i] * v;
      cross += u * conjf(v);
      u *= step[0];
      v *= step[1];
    }
    float det = nc * nc - crealf(cross * conjf(cross));
    /* Nearly collinear ramps: retain the sequential fit. */
    if (det < 0.1f * nc * nc) return false;
    complex float sa[2] = {(nc * s[0] - cross * s[1]) / det,
                           (nc * s[1] - conjf(cross) * s[0]) / det};
    complex float sb[2] = {(nc * t[0] - cross * t[1]) / det,
                           (nc * t[1] - conjf(cross) * t[0]) / det};
    float grad[2] = {0};
    u = v = 1;
    for (int i = 0; i < nc; i++) {
      complex float pa = sa[0] * conjf(u) + sa[1] * conjf(v);
      complex float pb = sb[0] * conjf(u) + sb[1] * conjf(v);
      complex float ra = va[i] - pa, rb = vb[i] - pb;
      if (pass == 2) {
        ha[i + 1] = pa;
        hb[i + 1] = pb;
        a[i + 1] = ra;
        b[i + 1] = rb;
      } else {
        float x = i - 0.5f * (nc - 1);
        grad[0] += x * cimagf(u * (conjf(sa[0]) * ra + conjf(sb[0]) * rb));
        grad[1] += x * cimagf(v * (conjf(sa[1]) * ra + conjf(sb[1]) * rb));
      }
      u *= step[0];
      v *= step[1];
    }
    if (pass == 2) break;
    for (int k = 0; k < 2; k++) {
      float power = crealf(sa[k] * conjf(sa[k]) + sb[k] * conjf(sb[k]));
      float bend = nc * (nc * nc - 1) * (1.0f / 12) * power;
      if (bend > 0) {
        float limit = 0.25f * TAU / (2 * nc);
        step[k] *= cmplx(fmaxf(-limit, fminf(limit, -grad[k] / bend)));
      }
    }
  }
  return true;
}

/* Each delayed copy is a phase ramp across the carriers. Find delays
 * common to both pilot rows, but fit their complex gains independently:
 * the paths can fade and turn between rows. Subtract each fitted ramp
 * before looking for the next one (matching pursuit). */
static void fit_pilot_paths(const struct OFDM *ofdm, complex float *a,
                            complex float *b, complex float *ha,
                            complex float *hb) {
  const bool qam16 = ofdm->bps == 4;
  const bool refine = qam16 || ofdm->cell_est == 4;
  kiss_fft_cfg ifft = ofdm->cell_ifft;
  const int nc = ofdm->nc;
  const int bins = 2 * nc;
  float total = 0.0f;
  complex float first = 1;
  float power[bins];
  for (int i = 1; i <= nc; i++) ha[i] = hb[i] = 0;
  for (int path = 0; path < 4; path++) {
    memset(power, 0, sizeof(power));
    pilot_power(ifft, nc, a, power);
    pilot_power(ifft, nc, b, power);
    int peak = 0;
    for (int k = 1; k < bins; k++)
      if (power[k] > power[peak]) peak = k;

    /* Parabola through the peak and its two neighbours, wrapping at
     * zero delay (the receive timing can be early or late). */
    float left = power[(peak + bins - 1) % bins];
    float right = power[(peak + 1) % bins];
    float d = (power[peak] - left) + (power[peak] - right);
    float bin = peak + (d > 0 ? 0.5f * (right - left) / d : 0);
    complex float step = cmplx(TAU * bin / bins);
    /* A parabola through the FFT bins leaves a small error between
     * bins. On 16-QAM and DATAC17 even a one-sample timing change moves
     * the decision-directed SNR by a dB. Take one bounded Newton
     * step on the two rows' summed power for the dominant path.
     * The centred first and second moments give its derivatives. */
    if (path == 0 && refine) {
      complex float sa[3] = {0}, sb[3] = {0}, phase = 1;
      for (int i = 1; i <= nc; i++) {
        float x = i - 0.5f * (nc + 1);
        complex float u = a[i] * phase, v = b[i] * phase;
        sa[0] += u;
        sb[0] += v;
        sa[1] += x * u;
        sb[1] += x * v;
        sa[2] += x * x * u;
        sb[2] += x * x * v;
        phase *= step;
      }
      float grad = cimagf(sa[1] * conjf(sa[0]) + sb[1] * conjf(sb[0]));
      float bend = crealf(sa[2] * conjf(sa[0]) + sb[2] * conjf(sb[0]) -
                          sa[1] * conjf(sa[1]) - sb[1] * conjf(sb[1]));
      if (bend > 0 && fabsf(grad) < 0.25f * TAU / bins * bend)
        step *= cmplx(-grad / bend);
    }
    complex float r = 1, sa = 0, sb = 0;
    float energy = 0;
    for (int i = 1; i <= nc; i++) {
      energy += crealf(a[i] * conjf(a[i]) + b[i] * conjf(b[i]));
      sa += a[i] * r;
      sb += b[i] * r;
      r *= step;
    }

    /* Do not fit peaks in pilot noise. A further path must account
     * for at least a quarter of the remaining power across both rows. */
    float fitted = crealf(sa * conjf(sa) + sb * conjf(sb)) / nc;
    if (path && fitted <= 0.25f * energy) break;
    if (refine) {
      if (path == 0) {
        total = energy;
        first = step;
      } else {
        /* The compensated pilot resolves a weak second path. Keep
         * the higher floor for later peaks in the residual. */
        if (fitted < (qam16 && path == 1 ? 0.004f : 0.02f) * total) break;
        if (qam16 && path == 1 && pilot_pair(nc, first, step, a, b, ha, hb)) continue;
      }
    }
    sa /= nc;
    sb /= nc;
    r = 1;
    for (int i = 1; i <= nc; i++) {
      ha[i] += sa * r;
      hb[i] += sb * r;
      a[i] -= sa * r;
      b[i] -= sb * r;
      r *= conjf(step);
    }
  }
}

/*
 * A channel estimate for every data cell (cell_est modes), from the two pilot
 * rows that bracket the modem frame:
 *
 *  - across carriers, each pilot row is smoothed, after the mean phase step
 *    from one carrier to the next (the timing offset inside the guard, and
 *    the channel's mean delay) is taken out, and put back after; without
 *    that, smoothing across carriers averages pilots of different phase.
 *    cell_est 1 smooths over 3 carriers ([1 2 1]), 2 over 5 ([1 2 3 2 1]):
 *    the wider window takes out more noise and follows a channel that
 *    changes fast across the band (a long delay spread) less well, which
 *    costs a 16-QAM rung more than a QPSK one. Mode 3 fits the paths
 *    directly instead: a long echo need not be smooth across carriers.
 *    Mode 4 fits the paths and adds half the smoothed residual. Close
 *    paths can look like one broad peak; some of the remaining signal
 *    is then real, but adding it all would bring back more pilot noise;
 *  - in time, the estimate for data row rr is the straight line from this
 *    frame's pilot to the next one's, so a channel that turns between the
 *    two pilots is followed rather than averaged.
 *
 * h_this and h_next get the smoothed pilots of the two rows, carriers 1..nc.
 */
static void cell_pilot_rows(struct OFDM *ofdm, complex float *h_this,
                            complex float *h_next) {
  static const float w5[5] = {1.0f, 2.0f, 3.0f, 2.0f, 1.0f};
  static const float w3[5] = {0.0f, 1.0f, 2.0f, 1.0f, 0.0f};
  const bool mixed = ofdm->cell_est == 4;
  const float *w = ofdm->cell_est == 2 || mixed ? w5 : w3;
  int nc = ofdm->nc;
  complex float a[nc + 2], b[nc + 2];
  complex float step = 0.0f;

  for (int i = 1; i <= nc; i++) {
    a[i] = ofdm->rx_sym[1][i] * conjf(ofdm->cell_pilots[i]);
    b[i] = ofdm->rx_sym[ofdm->ns + 1][i] * conjf(ofdm->cell_pilots[i]);
  }
  if (ofdm->cell_est == 3) {
    fit_pilot_paths(ofdm, a, b, h_this, h_next);
    return;
  }
  for (int i = 1; i < nc; i++)
    step += a[i + 1] * conjf(a[i]) + b[i + 1] * conjf(b[i]);
  step /= cabsf(step) + 1E-12f;
  /* Use the phase step of the original pilots. The fitter leaves
   * residuals in a and b and the fitted part in h_this and h_next. */
  if (mixed)
    fit_pilot_paths(ofdm, a, b, h_this, h_next);

  complex float r = 1.0f;
  for (int i = 1; i <= nc; i++) {
    r *= conjf(step);
    a[i] *= r;
    b[i] *= r;
  }
  r = 1.0f;
  for (int i = 1; i <= nc; i++) {
    complex float sa = 0.0f, sb = 0.0f;
    float sw = 0.0f;
    for (int k = -2; k <= 2; k++) {
      int c = i + k;
      if (c < 1 || c > nc || w[k + 2] == 0.0f) continue;
      sa += w[k + 2] * a[c];
      sb += w[k + 2] * b[c];
      sw += w[k + 2];
    }
    r *= step;
    if (mixed) {
      h_this[i] += 0.5f * r * sa / sw;
      h_next[i] += 0.5f * r * sb / sw;
    } else {
      h_this[i] = r * sa / sw;
      h_next[i] = r * sb / sw;
    }
  }
}

static void ofdm_demod_core(struct OFDM *ofdm, int *rx_bits) {
  int prev_timing_est = ofdm->timing_est;
  int i, j, k, rr, st, en;

  if (ofdm->rx_bpf_en) {
    assert(ofdm->rx_bpf != NULL);
    complex float *rxbuf_in = &ofdm->rxbuf[(ofdm->nrxbuf - ofdm->nin)];
    quisk_ccfFilter(rxbuf_in, rxbuf_in, ofdm->nin, ofdm->rx_bpf);
  }

  /*
   * get user and calculated freq offset
   */
  float woff_est = TAU * ofdm->foff_est_hz / ofdm->fs;

  /* update timing estimate ---------------------------------------------- */

  if (ofdm->timing_en == true) {
    /* update timing at start of every frame */

    st = ofdm->rxbufst + ofdm->samplespersymbol + ofdm->samplesperframe -
         (int)floorf((float)ofdm->ftwindowwidth / 2) + ofdm->timing_est;
    en = st + ofdm->samplesperframe - 1 + ofdm->samplespersymbol +
         ofdm->ftwindowwidth;

    complex float work[(en - st)];

    /*
     * Adjust for the frequency error by shifting the phase
     * using a conjugate multiply
     */
    for (j = 0, i = st; i < en; j++, i++) {
      work[j] = ofdm->rxbuf[i] * cmplxconj(woff_est * i);
    }

    int echo = 0;
    bool pair = ofdm->cell_est == 3 && ofdm->bps == 4;
    int ft_est = est_timing(ofdm, work, (en - st), 0.0f, &ofdm->timing_mx,
                            &ofdm->timing_valid, 1, pair ? &echo : NULL);

    ofdm->timing_est += ft_est - (int)ceilf((float)ofdm->ftwindowwidth / 2) + 1;

    if (ofdm->verbose > 2) {
      fprintf(stderr, "  ft_est: %2d timing_est: %2d sample_point: %2d\n",
              ft_est, ofdm->timing_est, ofdm->sample_point);
    }

    /* Track the strongest arrival as before. Start the FFT inside the
     * prefix of both copies: after the last arrival and before the
     * first arrival's prefix ends. Keep the four-sample guards if possible. */
    int early = ofdm->timing_est + min(0, echo);
    int late = ofdm->timing_est + max(0, echo);
    int margin = echo ? min(4, (ofdm->ncp - abs(echo)) / 2) : 4;
    ofdm->sample_point = max(late + margin, ofdm->sample_point);
    ofdm->sample_point = min(early + ofdm->ncp - margin, ofdm->sample_point);
  }

  /*
   * Convert the time-domain samples to the frequency-domain using the rx_sym
   * data matrix. This will be  Nc+2 carriers of 11 symbols.
   *
   * You will notice there are Nc+2 BPSK symbols for each pilot symbol, and
   * that there are Nc QPSK symbols for each data symbol.
   *
   *  XXXXXXXXXXXXXXXXX  <-- Timing Slip
   * PPPPPPPPPPPPPPPPPPP <-- Previous Frames Pilot
   *  DDDDDDDDDDDDDDDDD
   *  DDDDDDDDDDDDDDDDD
   *  DDDDDDDDDDDDDDDDD
   *  DDDDDDDDDDDDDDDDD      Ignore these past data symbols
   *  DDDDDDDDDDDDDDDDD
   *  DDDDDDDDDDDDDDDDD
   *  DDDDDDDDDDDDDDDDD
   * PPPPPPPPPPPPPPPPPPP <-- This Frames Pilot
   *  DDDDDDDDDDDDDDDDD
   *  DDDDDDDDDDDDDDDDD
   *  DDDDDDDDDDDDDDDDD
   *  DDDDDDDDDDDDDDDDD      These are the current data symbols to be decoded
   *  DDDDDDDDDDDDDDDDD
   *  DDDDDDDDDDDDDDDDD
   *  DDDDDDDDDDDDDDDDD
   * PPPPPPPPPPPPPPPPPPP <-- Next Frames Pilot
   *  DDDDDDDDDDDDDDDDD
   *  DDDDDDDDDDDDDDDDD
   *  DDDDDDDDDDDDDDDDD
   *  DDDDDDDDDDDDDDDDD      Ignore these next data symbols
   *  DDDDDDDDDDDDDDDDD
   *  DDDDDDDDDDDDDDDDD
   *  DDDDDDDDDDDDDDDDD
   * PPPPPPPPPPPPPPPPPPP <-- Future Frames Pilot
   *  XXXXXXXXXXXXXXXXX  <-- Timing Slip
   *
   * So this algorithm will have seven data symbols and four pilot symbols to
   * process. The average of the four pilot symbols is our phase estimation.
   */
  for (i = 0; i < (ofdm->ns + 3); i++) {
    for (j = 0; j < (ofdm->nc + 2); j++) {
      ofdm->rx_sym[i][j] = 0.0f;
    }
  }

  /*
   * "Previous" pilot symbol is one modem frame above.
   */
  st = ofdm->rxbufst + ofdm->samplespersymbol + 1 + ofdm->sample_point;
  en = st + ofdm->m;

  complex float work[ofdm->m];

  /* down-convert at current timing instant------------------------------- */

  for (k = 0, j = st; j < en; k++, j++) {
    work[k] = ofdm->rxbuf[j] * cmplxconj(woff_est * j);
  }

  /*
   * Each symbol is of course ofdm->samplespersymbol samples long and
   * becomes Nc+2 carriers after DFT.
   *
   * We put this carrier pilot symbol at the top of our matrix:
   *
   * 1 .................. Nc+2
   *
   * +----------------------+
   * |    Previous Pilot    |  rx_sym[0]
   * +----------------------+
   * |                      |
   *
   */
  dft(ofdm, ofdm->rx_sym[0], work);

  /*
   * "This" pilot comes after the extra symbol allotted at the top, and after
   * the "previous" pilot and previous data symbols (let's call it, the previous
   * modem frame).
   *
   * So we will now be starting at "this" pilot symbol, and continuing to the
   * "next" pilot symbol.
   *
   * In this routine we also process the current data symbols.
   */
  for (rr = 0; rr < (ofdm->ns + 1); rr++) {
    st = ofdm->rxbufst + ofdm->samplespersymbol + ofdm->samplesperframe +
         (rr * ofdm->samplespersymbol) + 1 + ofdm->sample_point;
    en = st + ofdm->m;

    /* down-convert at current timing instant----------------------------------
     */

    for (k = 0, j = st; j < en; k++, j++) {
      work[k] = ofdm->rxbuf[j] * cmplxconj(woff_est * j);
    }

    /*
     * We put these Nc+2 carrier symbols into our matrix after the previous
     * pilot:
     *
     * 1 .................. Nc+2
     * |    Previous Pilot    |  rx_sym[0]
     * +----------------------+
     * |      This Pilot      |  rx_sym[1]
     * +----------------------+
     * |         Data         |  rx_sym[2]
     * +----------------------+
     * |         Data         |  rx_sym[3]
     * +----------------------+
     * |         Data         |  rx_sym[4]
     * +----------------------+
     * |         Data         |  rx_sym[5]
     * +----------------------+
     * |         Data         |  rx_sym[6]
     * +----------------------+
     * |         Data         |  rx_sym[7]
     * +----------------------+
     * |         Data         |  rx_sym[8]
     * +----------------------+
     * |      Next Pilot      |  rx_sym[9]
     * +----------------------+
     * |                      |  rx_sym[10]
     */
    dft(ofdm, ofdm->rx_sym[rr + 1], work);
  }

  /*
   * OK, now we want to process to the "future" pilot symbol. This is after
   * the "next" modem frame.
   *
   * We are ignoring the data symbols between the "next" pilot and "future"
   * pilot. We only want the "future" pilot symbol, to perform the averaging of
   * all pilots.
   */
  st = ofdm->rxbufst + ofdm->samplespersymbol + (3 * ofdm->samplesperframe) +
       1 + ofdm->sample_point;
  en = st + ofdm->m;

  /* down-convert at current timing instant------------------------------- */

  for (k = 0, j = st; j < en; k++, j++) {
    work[k] = ofdm->rxbuf[j] * cmplxconj(woff_est * j);
  }

  /*
   * We put the future pilot after all the previous symbols in the matrix:
   *
   * 1 .................. Nc+2
   *
   * |                      |  rx_sym[9]
   * +----------------------+
   * |     Future Pilot     |  rx_sym[10]
   * +----------------------+
   */
  dft(ofdm, ofdm->rx_sym[ofdm->ns + 2], work);

  /*
   * We are finished now with the DFT and down conversion
   * From here on down we are in the frequency domain
   */

  /* est freq err based on all carriers ---------------------------------- */

  if (ofdm->foff_est_en == true) {
    /*
     * sym[1] is 'this' pilot symbol, sym[9] is 'next' pilot symbol.
     *
     * By subtracting the two averages of these pilots, we find the frequency
     * by the change in phase over time.
     */
    complex float freq_err_rect =
        conjf(vector_sum(ofdm->rx_sym[1], ofdm->nc + 2)) *
        vector_sum(ofdm->rx_sym[ofdm->ns + 1], ofdm->nc + 2);

    /* prevent instability in atan(im/re) when real part near 0 */

    freq_err_rect += 1E-6f;

    float freq_err_hz = cargf(freq_err_rect) * ofdm->rs / (TAU * ofdm->ns);
    if (ofdm->foff_limiter) {
      /* optionally tame updates in low SNR channels */
      if (freq_err_hz > 1.0) freq_err_hz = 1.0;
      if (freq_err_hz < -1.0) freq_err_hz = -1.0;
    }
    ofdm->foff_est_hz += (ofdm->foff_est_gain * freq_err_hz);
  }

  /* OK - now estimate and correct pilot phase  -------------------------- */

  complex float aphase_est_pilot_rect;
  float aphase_est_pilot[ofdm->nc + 2];
  float aamp_est_pilot[ofdm->nc + 2];

  for (i = 0; i < (ofdm->nc + 2); i++) {
    aphase_est_pilot[i] = 10.0f;
    aamp_est_pilot[i] = 0.0f;
  }

  for (i = 1; i < (ofdm->nc + 1);
       i++) { /* ignore first and last carrier for count */
    if (ofdm->phase_est_bandwidth == low_bw) {
      complex float symbol[3];

      /*
       * Use all pilots normally, results in low SNR performance,
       * but will fall over in high Doppler propagation
       *
       * Basically we divide the Nc+2 pilots into groups of 3
       * Then average the phase surrounding each of the data symbols.
       */
      for (k = 0, j = (i - 1); k < 3; k++, j++) {
        symbol[k] = ofdm->rx_sym[1][j] *
                    conjf(ofdm->pilots[j]); /* this pilot conjugate */
      }

      aphase_est_pilot_rect = vector_sum(symbol, 3);

      for (k = 0, j = (i - 1); k < 3; k++, j++) {
        symbol[k] = ofdm->rx_sym[ofdm->ns + 1][j] *
                    conjf(ofdm->pilots[j]); /* next pilot conjugate */
      }

      aphase_est_pilot_rect += vector_sum(symbol, 3);

      /* use pilots in past and future */

      for (k = 0, j = (i - 1); k < 3; k++, j++) {
        symbol[k] =
            ofdm->rx_sym[0][j] * conjf(ofdm->pilots[j]); /* previous pilot */
      }

      aphase_est_pilot_rect += vector_sum(symbol, 3);

      for (k = 0, j = (i - 1); k < 3; k++, j++) {
        symbol[k] = ofdm->rx_sym[ofdm->ns + 2][j] *
                    conjf(ofdm->pilots[j]); /* future pilot */
      }

      aphase_est_pilot_rect += vector_sum(symbol, 3);

      /* amplitude is estimated over 12 pilots */
      aphase_est_pilot_rect /= 12.0f;

      aphase_est_pilot[i] = cargf(aphase_est_pilot_rect);
      aamp_est_pilot[i] = cabsf(aphase_est_pilot_rect);
    } else {
      assert(ofdm->phase_est_bandwidth == high_bw);

      /*
       * Use only symbols at 'this' and 'next' to quickly track changes
       * in phase due to high Doppler spread in propagation (no neighbor
       * averaging).
       *
       * As less pilots are averaged, low SNR performance will be poorer
       */
      aphase_est_pilot_rect =
          ofdm->rx_sym[1][i] *
          conjf(ofdm->pilots[i]); /* "this" pilot conjugate */
      aphase_est_pilot_rect +=
          ofdm->rx_sym[ofdm->ns + 1][i] *
          conjf(ofdm->pilots[i]); /* "next" pilot conjugate */

      /* we estimate over 2 pilots */
      aphase_est_pilot_rect /= 2.0f;
      aphase_est_pilot[i] = cargf(aphase_est_pilot_rect);

      if (ofdm->amp_est_mode == 0) {
        // legacy 700D ampl est method
        aamp_est_pilot[i] = cabsf(aphase_est_pilot_rect);
      } else {
        aamp_est_pilot[i] = cabsf(ofdm->rx_sym[1][i]) +
                            cabsf(ofdm->rx_sym[ofdm->ns + 1][i]) / 2.0;
      }
    }

    aphase_est_pilot[i] = cargf(aphase_est_pilot_rect);
    aamp_est_pilot[i] = cabsf(aphase_est_pilot_rect);
  }

  /*
   * correct the phase offset using phase estimate, and demodulate
   * bits, separate loop as it runs across cols (carriers) to get
   * frame bit ordering correct
   */
  complex float rx_corr;
  int abit[ofdm->bps];
  int bit_index = 0;
  float sum_amp = 0.0f;

  bool cell = ofdm->cell_est && ofdm->phase_est_en && !ofdm->dpsk_en;
  complex float h_this[ofdm->nc + 2], h_next[ofdm->nc + 2];
  if (cell) cell_pilot_rows(ofdm, h_this, h_next);

  for (rr = 0; rr < ofdm->rowsperframe; rr++) {
    /*
     * Note the i starts with the second carrier, ends with Nc+1.
     * so we ignore the first and last carriers.
     *
     * Also note we are using sym[2..8] or the seven data symbols.
     */
    for (i = 1; i < (ofdm->nc + 1); i++) {
      float amp = aamp_est_pilot[i];
      float phase = aphase_est_pilot[i];
      if (cell) {
        float t = (float)(rr + 1) / (float)ofdm->ns;
        complex float h = (1.0f - t) * h_this[i] + t * h_next[i];
        amp = cabsf(h);
        phase = cargf(h);
        rx_corr = ofdm->rx_sym[rr + 2][i] * conjf(h) / (amp + 1E-12f);
      } else if (ofdm->phase_est_en == true) {
        if (ofdm->dpsk_en == true) {
          /* differential detection, using pilot as reference at start of frame
           */
          rx_corr = ofdm->rx_sym[rr + 2][i] *
                    cmplxconj(cargf(ofdm->rx_sym[rr + 1][i]));
        } else {
          /* regular coherent detection */
          rx_corr = ofdm->rx_sym[rr + 2][i] * cmplxconj(aphase_est_pilot[i]);
        }
      } else {
        rx_corr = ofdm->rx_sym[rr + 2][i];
      }

      /*
       * Output complex data symbols after phase correction;
       * (_np = no pilots) the pilot symbols have been removed
       */
      ofdm->rx_np[(rr * ofdm->nc) + (i - 1)] = rx_corr;

      /*
       * Note even though amp ests are the same for each col,
       * the FEC decoder likes to have one amplitude per symbol
       * so convenient to log them all
       */
      ofdm->rx_amp[(rr * ofdm->nc) + (i - 1)] = amp;
      sum_amp += amp;

      /*
       * Note like amps in this implementation phase ests are the
       * same for each col, but we log them for each symbol anyway
       */
      ofdm->aphase_est_pilot_log[(rr * ofdm->nc) + (i - 1)] = phase;

      if (ofdm->bps == 2) qpsk_demod(rx_corr, abit);
      if (ofdm->bps == 4) qam16_demod(rx_corr, abit, amp);
      if (ofdm->bps == 6) qam64_demod(rx_corr, abit, amp);
      for (int i = 0; i < ofdm->bps; i++)
        rx_bits[bit_index++] = abit[ofdm->bps - 1 - i];
    }
  }

  /* update mean amplitude estimate for LDPC decoder scaling */

  ofdm->mean_amp =
      0.9f * ofdm->mean_amp + 0.1f * sum_amp / (ofdm->rowsperframe * ofdm->nc);

  /* Adjust nin to take care of sample clock offset */

  ofdm->nin = ofdm->samplesperframe;

  if (ofdm->timing_en == true) {
    ofdm->clock_offset_counter += (prev_timing_est - ofdm->timing_est);

    int thresh = ofdm->samplespersymbol / 8;
    int tshift = ofdm->samplespersymbol / 4;

    if (ofdm->timing_est > thresh) {
      ofdm->nin = ofdm->samplesperframe + tshift;
      ofdm->timing_est -= tshift;
      ofdm->sample_point -= tshift;
    } else if (ofdm->timing_est < -thresh) {
      ofdm->nin = ofdm->samplesperframe - tshift;
      ofdm->timing_est += tshift;
      ofdm->sample_point += tshift;
    }
  }

  // use internal rxbuf samples if they are available
  int rxbufst_next = ofdm->rxbufst + ofdm->nin;
  if (rxbufst_next + ofdm->nrxbufmin <= ofdm->nrxbuf) {
    ofdm->rxbufst = rxbufst_next;
    ofdm->nin = 0;
  }
}

/*
 * Returns an estimate of Es/No in dB - see esno_est.m for more info
 */
float ofdm_esno_est_calc(complex float *rx_sym, int nsym) {
  float sig_var = 0;
  float step = 1.0f / nsym;
  for (int i = 0; i < nsym; i++) sig_var += (cnormf(rx_sym[i]) * step);
  float sig_rms = sqrtf(sig_var);

  float sum_x = 0.0f;
  float sum_xx = 0.0f;
  int n = 0;
  for (int i = 0; i < nsym; i++) {
    complex float s = rx_sym[i];

    if (cabsf(s) > sig_rms) {
      if (fabs(crealf(s)) > fabs(cimagf(s))) {
        sum_x += cimagf(s);
        sum_xx += cimagf(s) * cimagf(s);
      } else {
        sum_x += crealf(s);
        sum_xx += crealf(s) * crealf(s);
      }
      n++;
    }
  }

  float noise_var;
  if (n > 1)
    noise_var = (n * sum_xx - sum_x * sum_x) / (n * (n - 1));
  else
    noise_var = sig_var;
  noise_var *= 2.0f;

  float EsNodB = 10.0f * log10f((1E-12f + sig_var) / (1E-12f + noise_var));
  assert(isnan(EsNodB) == 0);
  return EsNodB;
}

/* On DATAC17 a short echo can leave a phase error on a particular
 * carrier even when the data decode cleanly. Rotate each QPSK decision
 * onto +I. Remove the mean Q displacement separately on each carrier
 * between consecutive pilot rows; measure the remaining scatter over
 * all symbols, including carriers below the packet RMS. */
static float datac17_esno(const struct OFDM *ofdm, const complex float *syms,
                          int n) {
  const int nc = ofdm->nc, rows = ofdm->ns - 1;
  assert(nc > 0 && rows > 1 && n % (rows * nc) == 0);
  double power = 0, variance = 0;
  for (int base = 0; base < n; base += rows * nc) {
    for (int k = 0; k < nc; k++) {
      double sum = 0, sum2 = 0;
      for (int j = 0; j < rows; j++) {
        complex float z = syms[base + j * nc + k];
        float x = crealf(z), y = cimagf(z);
        float q = fabsf(x) >= fabsf(y) ? (x < 0 ? -y : y) : (y < 0 ? x : -x);
        power += x * x + y * y;
        sum += q;
        sum2 += q * q;
      }
      variance += sum2 - sum * sum / rows;
    }
  }
  /* Two noise components and one degree of freedom spent on each mean. */
  double noise = 2.0 * fmax(variance, 0) * rows / (rows - 1);
  return 10.0f * log10f((power + 1E-12) / (noise + 1E-12));
}

float ofdm_snr_from_esno(struct OFDM *ofdm, float EsNodB) {
  float cyclic_power = 10.0f * log10f((float)(ofdm->ncp + ofdm->m) / ofdm->m);
  return EsNodB + 10.0f * log10f((float)(ofdm->nc * ofdm->rs) / 3000.0f) +
         cyclic_power;
}

/*
 * state machine for 700D/2020
 */
void ofdm_sync_state_machine_voice1(struct OFDM *ofdm, uint8_t *rx_uw) {
  int i;

  State next_state = ofdm->sync_state;

  ofdm->sync_start = false;
  ofdm->sync_end = false;

  if (ofdm->sync_state == search) {
    if (ofdm->timing_valid) {
      ofdm->frame_count = 0;
      ofdm->sync_counter = 0;
      ofdm->sync_start = true;
      ofdm->clock_offset_counter = 0;
      next_state = trial;
    }
  }

  if ((ofdm->sync_state == synced) || (ofdm->sync_state == trial)) {
    ofdm->frame_count++;

    /*
     * freq offset est may be too far out, and has aliases every 1/Ts, so
     * we use a Unique Word to get a really solid indication of sync.
     */
    ofdm->uw_errors = 0;

    for (i = 0; i < ofdm->nuwbits; i++) {
      ofdm->uw_errors += ofdm->tx_uw[i] ^ rx_uw[i];
    }

    /*
     * during trial sync we don't tolerate errors so much, we look
     * for 3 consecutive frames with low error rate to confirm sync
     */
    if (ofdm->sync_state == trial) {
      if (ofdm->uw_errors > 2) {
        /* if we exceed thresh stay in trial sync */

        ofdm->sync_counter++;
        ofdm->frame_count = 0;
      }

      if (ofdm->sync_counter == 2) {
        /* if we get two bad frames drop sync and start again */

        next_state = search;
        ofdm->phase_est_bandwidth = high_bw;
      }

      if (ofdm->frame_count == 4) {
        /* three good frames, sync is OK! */

        next_state = synced;
        /* change to low bandwidth, but more accurate phase estimation */
        /* but only if not locked to high */

        if (ofdm->phase_est_bandwidth_mode != LOCKED_PHASE_EST) {
          ofdm->phase_est_bandwidth = low_bw;
        }
      }
    }

    /* once we have synced up we tolerate a higher error rate to wait out fades
     */

    if (ofdm->sync_state == synced) {
      if (ofdm->uw_errors > 2) {
        ofdm->sync_counter++;
      } else {
        ofdm->sync_counter = 0;
      }

      if ((ofdm->sync_mode == autosync) && (ofdm->sync_counter > 6)) {
        /* run of consecutive bad frames ... drop sync */

        next_state = search;
        ofdm->phase_est_bandwidth = high_bw;
      }
    }
  }

  ofdm->last_sync_state = ofdm->sync_state;
  ofdm->sync_state = next_state;
}

/*
 *  data (streaming mode) state machine
 */
void ofdm_sync_state_machine_data_streaming(struct OFDM *ofdm, uint8_t *rx_uw) {
  State next_state = ofdm->sync_state;
  int i;

  ofdm->sync_start = ofdm->sync_end = 0;

  if (ofdm->sync_state == search) {
    if (ofdm->timing_valid != 0) {
      ofdm->sync_start = true;
      ofdm->sync_counter = 0;
      next_state = trial;
    }
  }

  ofdm->uw_errors = 0;
  for (i = 0; i < ofdm->nuwbits; i++) {
    ofdm->uw_errors += ofdm->tx_uw[i] ^ rx_uw[i];
  }

  if (ofdm->sync_state == trial) {
    if (ofdm->uw_errors < ofdm->bad_uw_errors) {
      next_state = synced;
      ofdm->packet_count = 0;
      ofdm->modem_frame = ofdm->nuwframes;
    } else {
      ofdm->sync_counter++;

      if (ofdm->sync_counter > ofdm->np) {
        next_state = search;
      }
    }
  }

  // Note if frameperburst==0 we don't ever lose sync, which is useful for
  // stream based testing or external control of state machine

  if (ofdm->sync_state == synced) {
    ofdm->modem_frame++;

    if (ofdm->modem_frame >= ofdm->np) {
      ofdm->modem_frame = 0;
      ofdm->packet_count++;
      if (ofdm->packetsperburst) {
        if (ofdm->packet_count >= ofdm->packetsperburst) next_state = search;
      }
    }
  }

  ofdm->last_sync_state = ofdm->sync_state;
  ofdm->sync_state = next_state;
}

/*
 *  data (burst mode) state machine
 */
void ofdm_sync_state_machine_data_burst(struct OFDM *ofdm, uint8_t *rx_uw) {
  State next_state = ofdm->sync_state;
  int i;

  ofdm->sync_start = ofdm->sync_end = 0;

  if (ofdm->sync_state == search) {
    if (ofdm->timing_valid != 0) {
      ofdm->sync_start = true;
      ofdm->sync_counter = 0;
      next_state = trial;
    }
  }

  ofdm->uw_errors = 0;
  for (i = 0; i < ofdm->nuwbits; i++) {
    ofdm->uw_errors += ofdm->tx_uw[i] ^ rx_uw[i];
  }

  /* pre or post-amble has told us this is the start of the packet.  Confirm we
    have a valid frame by checking the UW after the modem frames containing
    the UW have been received */
  if (ofdm->sync_state == trial) {
    ofdm->sync_counter++;
    if (ofdm->sync_counter == ofdm->nuwframes) {
      if (ofdm->uw_errors < ofdm->bad_uw_errors) {
        next_state = synced;
        ofdm->modem_frame = ofdm->nuwframes;
      } else {
        next_state = search;
        // reset rxbuf to make sure we only ever do a postamble loop once
        // through same samples
        ofdm->rxbufst = ofdm->nrxbufhistory;
        for (int i = 0; i < ofdm->nrxbuf; i++) ofdm->rxbuf[i] = 0;
        ofdm->uw_fails++;
      }
    }
  }

  if (ofdm->sync_state == synced) {
    ofdm->modem_frame++;
    if (ofdm->modem_frame >= ofdm->np) {
      ofdm->modem_frame = 0;
      ofdm->packet_count++;
      if (ofdm->packetsperburst) {
        if (ofdm->packet_count >= ofdm->packetsperburst) {
          next_state = search;
          // reset rxbuf to make sure we only ever do a postamble loop once
          // through same samples
          ofdm->rxbufst = ofdm->nrxbufhistory;
          for (int i = 0; i < ofdm->nrxbuf; i++) ofdm->rxbuf[i] = 0;
        }
      }
    }
  }

  ofdm->last_sync_state = ofdm->sync_state;
  ofdm->sync_state = next_state;
}

void ofdm_sync_state_machine_voice2(struct OFDM *ofdm, uint8_t *rx_uw) {
  int i;

  State next_state = ofdm->sync_state;

  ofdm->sync_start = false;
  ofdm->sync_end = false;

  if (ofdm->sync_state == search) {
    if (ofdm->timing_valid) {
      ofdm->frame_count = 0;
      ofdm->sync_counter = 0;
      ofdm->sync_start = true;
      ofdm->clock_offset_counter = 0;
      next_state = trial;
    }
  }

  if ((ofdm->sync_state == synced) || (ofdm->sync_state == trial)) {
    ofdm->frame_count++;

    ofdm->uw_errors = 0;
    for (i = 0; i < ofdm->nuwbits; i++) {
      ofdm->uw_errors += ofdm->tx_uw[i] ^ rx_uw[i];
    }

    if (ofdm->sync_state == trial) {
      if (ofdm->uw_errors <= ofdm->bad_uw_errors)
        next_state = synced;
      else
        next_state = search;
    }

    if (ofdm->sync_state == synced) {
      if (ofdm->uw_errors > ofdm->bad_uw_errors) {
        ofdm->sync_counter++;
      } else {
        ofdm->sync_counter = 0;
      }

      if (ofdm->sync_counter == 6) {
        /* run of consecutive bad frames ... drop sync */
        next_state = search;
      }
    }
  }

  ofdm->last_sync_state = ofdm->sync_state;
  ofdm->sync_state = next_state;
}

/* mode based dispatcher for sync state machines */
void ofdm_sync_state_machine(struct OFDM *ofdm, uint8_t *rx_uw) {
  if (!strcmp(ofdm->state_machine, "voice1"))
    ofdm_sync_state_machine_voice1(ofdm, rx_uw);
  if (!strcmp(ofdm->state_machine, "data")) {
    if (strcmp(ofdm->data_mode, "streaming") == 0)
      ofdm_sync_state_machine_data_streaming(ofdm, rx_uw);
    else
      ofdm_sync_state_machine_data_burst(ofdm, rx_uw);
  }
  if (!strcmp(ofdm->state_machine, "voice2"))
    ofdm_sync_state_machine_voice2(ofdm, rx_uw);
}

/*---------------------------------------------------------------------------* \

  FUNCTIONS...: ofdm_set_sync
  AUTHOR......: David Rowe
  DATE CREATED: May 2018

  External control of sync state machine.
  Ensure this is called in the same thread as ofdm_sync_state_machine().

\*---------------------------------------------------------------------------*/

void ofdm_set_sync(struct OFDM *ofdm, int sync_cmd) {
  assert(ofdm != NULL);

  switch (sync_cmd) {
    case UN_SYNC:
      /* force manual unsync, which will cause sync state machine to
         have re-attempt sync */
      ofdm->sync_state = search;
      /* and search from where the state machine does: a postamble sync
         backed rxbufst up np frames, and the next one would take it below
         rxbuf (the SIGSEGV of PR #455's sweep) */
      ofdm->rxbufst = ofdm->nrxbufhistory;
      /* clear rxbuf so we don't try to sync on any existing OFDM signals
         in buffer */
      for (int i = 0; i < ofdm->nrxbuf; i++) ofdm->rxbuf[i] = 0.0f;
      break;
    case AUTO_SYNC:
      /* normal operating mode - sync state machine decides when to unsync */
      ofdm->sync_mode = autosync;
      break;
    case MANUAL_SYNC:
      /*
       * allow sync state machine to sync, but not to unsync, the
       * operator will decide that manually
       */
      ofdm->sync_mode = manualsync;
      break;
    default:
      assert(0);
  }
}

/*---------------------------------------------------------------------------*\

  FUNCTION....: ofdm_get_demod_stats()
  AUTHOR......: David Rowe
  DATE CREATED: May 2018

  Fills stats structure with a bunch of demod information. Call once per
  packet.

\*---------------------------------------------------------------------------*/

/*
 * Es/No in dB, decision-directed: noise is the distance from each symbol to
 * the nearest constellation point, scaled by the symbol's own amplitude
 * estimate (as qam16_demod() and qam64_demod() decide it); signal is the
 * received power.  For 16-QAM and 64-QAM, where ofdm_esno_est_calc() counts
 * the constellation's own amplitude levels as noise.  Not for QPSK: its
 * amplitude estimates are not on the constellation's scale (qpsk_demod()
 * never uses them), and on the ch reference this read lower than
 * ofdm_esno_est_calc() (DATAC3: 8.5 dB at 22).
 */
float ofdm_esno_est_dd(int bps, complex float *rx_sym, float *rx_amp, int nsym) {
  const complex float *pts = bps == 4 ? qam16 : qpsk;
  int npts = bps == 4 ? 16 : 4;
  float sig_var = 0.0f, noise_var = 0.0f;
  for (int i = 0; i < nsym; i++) {
    float amp = rx_amp[i] + 1E-12f;
    complex float z = rx_sym[i] / amp;
    float best = 1E12f;
    if (bps == 6) {
      best = cnormf(z - qam64_nearest(z));
    } else {
      for (int k = 0; k < npts; k++) {
        float d = cnormf(z - pts[k]);
        if (d < best) best = d;
      }
    }
    sig_var += cnormf(rx_sym[i]);
    noise_var += best * amp * amp;
  }
  float EsNodB = 10.0f * log10f((1E-12f + sig_var) / (1E-12f + noise_var));
  assert(isnan(EsNodB) == 0);
  return EsNodB;
}

void ofdm_get_demod_stats(struct OFDM *ofdm, struct MODEM_STATS *stats,
                          complex float *rx_syms, int Nsymsperpacket) {
  stats->Nc = ofdm->nc;
  assert(stats->Nc <= MODEM_STATS_NC_MAX);

  float EsNodB = ofdm->cell_est == 4
                     ? datac17_esno(ofdm, rx_syms, Nsymsperpacket)
                     : ofdm_esno_est_calc(rx_syms, Nsymsperpacket);
  float SNR3kdB = ofdm_snr_from_esno(ofdm, EsNodB);

  if (strlen(ofdm->data_mode))
    /* no smoothing as we have a large number of symbols per packet */
    stats->snr_est = SNR3kdB;
  else {
    /* in voice modes we further smooth SNR est, fast attack, slow decay */
    if (SNR3kdB > stats->snr_est)
      stats->snr_est = SNR3kdB;
    else
      stats->snr_est = 0.9f * stats->snr_est + 0.1f * SNR3kdB;
  }
  stats->sync = ((ofdm->sync_state == synced) || (ofdm->sync_state == trial));
  stats->foff = ofdm->foff_est_hz;
  stats->rx_timing = ofdm->timing_est;

  float total = ofdm->frame_count * ofdm->samplesperframe;
  stats->clock_offset = 0;
  if (total != 0.0f) {
    stats->clock_offset = ofdm->clock_offset_counter / total;
  }

  stats->sync_metric = ofdm->timing_mx;
  stats->pre = ofdm->pre;
  stats->post = ofdm->post;
  stats->uw_fails = ofdm->uw_fails;

#ifndef __EMBEDDED__
  assert(Nsymsperpacket % ofdm->nc == 0);
  int Nrowsperpacket = Nsymsperpacket / ofdm->nc;
  assert(Nrowsperpacket <= MODEM_STATS_NR_MAX);
  stats->nr = Nrowsperpacket;
  for (int c = 0; c < ofdm->nc; c++) {
    for (int r = 0; r < Nrowsperpacket; r++) {
      complex float rot = rx_syms[r * ofdm->nc + c] * cmplx(ROT45);
      stats->rx_symbols[r][c].real = crealf(rot);
      stats->rx_symbols[r][c].imag = cimagf(rot);
    }
  }
#endif
}

/*
 * Assemble packet of bits from UW, payload bits, and txt bits
 */
void ofdm_assemble_psk_modem_packet(struct OFDM *ofdm, uint8_t modem_frame[],
                                    uint8_t payload_bits[],
                                    uint8_t txt_bits[]) {
  int s, t;

  int p = 0;
  int u = 0;

  for (s = 0; s < (ofdm->bitsperpacket - ofdm->ntxtbits); s++) {
    if ((u < ofdm->nuwbits) && (s == ofdm->uw_ind[u])) {
      modem_frame[s] = ofdm->tx_uw[u++];
    } else {
      modem_frame[s] = payload_bits[p++];
    }
  }

  assert(u == ofdm->nuwbits);
  assert(p == (ofdm->bitsperpacket - ofdm->nuwbits - ofdm->ntxtbits));

  for (t = 0; s < ofdm->bitsperframe; s++, t++) {
    modem_frame[s] = txt_bits[t];
  }

  assert(t == ofdm->ntxtbits);
}

/*
 * Assemble packet of symbols from UW, payload symbols, and txt bits
 */
void ofdm_assemble_psk_modem_packet_symbols(struct OFDM *ofdm,
                                            complex float modem_packet[],
                                            COMP payload_syms[],
                                            uint8_t txt_bits[]) {
  complex float *payload =
      (complex float *)&payload_syms[0];  // complex has same memory layout
  int Nsymsperpacket = ofdm->bitsperpacket / ofdm->bps;
  int Nuwsyms = ofdm->nuwbits / ofdm->bps;
  int Ntxtsyms = ofdm->ntxtbits / ofdm->bps;
  int dibit[2];
  int s, t;

  int p = 0;
  int u = 0;

  for (s = 0; s < (Nsymsperpacket - Ntxtsyms); s++) {
    if ((u < Nuwsyms) && (s == ofdm->uw_ind_sym[u])) {
      modem_packet[s] = ofdm->tx_uw_syms[u++];
    } else {
      modem_packet[s] = payload[p++];
    }
  }

  assert(u == Nuwsyms);
  assert(p == (Nsymsperpacket - Nuwsyms - Ntxtsyms));

  /* txt bit insertion only works for QPSK at this stage, however QAM modes
   * generally has no txt bits  */
  assert((Ntxtsyms == 0) || (ofdm->bps == 2));
  for (t = 0; s < Nsymsperpacket; s++, t += 2) {
    dibit[1] = txt_bits[t] & 0x1;
    dibit[0] = txt_bits[t + 1] & 0x1;
    modem_packet[s] = qpsk_mod(dibit);
  }

  assert(t == ofdm->ntxtbits);
}

/*
 * Disassemble a received packet of symbols into UW bits and payload data
 * symbols
 */
void ofdm_disassemble_psk_modem_packet(struct OFDM *ofdm,
                                       complex float rx_syms[], float rx_amps[],
                                       COMP codeword_syms[],
                                       float codeword_amps[],
                                       short txt_bits[]) {
  complex float *codeword =
      (complex float *)&codeword_syms[0];  // complex has same memory layout
  int Nsymsperpacket = ofdm->bitsperpacket / ofdm->bps;
  int Nuwsyms = ofdm->nuwbits / ofdm->bps;
  int Ntxtsyms = ofdm->ntxtbits / ofdm->bps;
  int bits[ofdm->bps];
  int s, t;

  int p = 0;
  int u = 0;

  for (s = 0; s < (Nsymsperpacket - Ntxtsyms); s++) {
    if ((u < Nuwsyms) && (s == ofdm->uw_ind_sym[u])) {
      u++;
    } else {
      codeword[p] = rx_syms[s];
      codeword_amps[p] = rx_amps[s];
      p++;
    }
  }

  assert(u == Nuwsyms);
  assert(p == (Nsymsperpacket - Nuwsyms - Ntxtsyms));

  for (t = 0; s < Nsymsperpacket; s++, t += ofdm->bps) {
    if (ofdm->bps == 2) qpsk_demod(rx_syms[s], bits);
    if (ofdm->bps == 4) qam16_demod(rx_syms[s], bits, rx_amps[s]);
    if (ofdm->bps == 6) qam64_demod(rx_syms[s], bits, rx_amps[s]);

    for (int i = 0; i < ofdm->bps; i++)
      txt_bits[t + i] = bits[ofdm->bps - 1 - i];
  }

  assert(t == ofdm->ntxtbits);
}

/*
 * Disassemble a received packet of symbols into UW bits and payload data
 * symbols
 */
void ofdm_disassemble_psk_modem_packet_with_text_amps(
    struct OFDM *ofdm, complex float rx_syms[], float rx_amps[],
    COMP codeword_syms[], float codeword_amps[], short txt_bits[],
    int *textIndex) {
  complex float *codeword =
      (complex float *)&codeword_syms[0];  // complex has same memory layout
  int Nsymsperpacket = ofdm->bitsperpacket / ofdm->bps;
  int Nuwsyms = ofdm->nuwbits / ofdm->bps;
  int Ntxtsyms = ofdm->ntxtbits / ofdm->bps;
  int bits[ofdm->bps];
  int s, t;

  int p = 0;
  int u = 0;

  assert(textIndex != NULL);

  for (s = 0; s < (Nsymsperpacket - Ntxtsyms); s++) {
    if ((u < Nuwsyms) && (s == ofdm->uw_ind_sym[u])) {
      u++;
    } else {
      codeword[p] = rx_syms[s];
      codeword_amps[p] = rx_amps[s];
      p++;
    }
  }

  assert(u == Nuwsyms);
  assert(p == (Nsymsperpacket - Nuwsyms - Ntxtsyms));

  *textIndex = s;
  for (t = 0; s < Nsymsperpacket; s++, t += ofdm->bps) {
    if (ofdm->bps == 2) qpsk_demod(rx_syms[s], bits);
    if (ofdm->bps == 4) qam16_demod(rx_syms[s], bits, rx_amps[s]);
    if (ofdm->bps == 6) qam64_demod(rx_syms[s], bits, rx_amps[s]);

    for (int i = 0; i < ofdm->bps; i++)
      txt_bits[t + i] = bits[ofdm->bps - 1 - i];
  }

  assert(t == ofdm->ntxtbits);
}

/*
 * Extract just the UW from the packet
 */
void ofdm_extract_uw(struct OFDM *ofdm, complex float rx_syms[],
                     float rx_amps[], uint8_t rx_uw[]) {
  int Nsymsperframe = ofdm->bitsperframe / ofdm->bps;
  int Nuwsyms = ofdm->nuwbits / ofdm->bps;
  int s, u;

  for (s = 0, u = 0; s < Nsymsperframe * ofdm->nuwframes; s++) {
    if ((u < Nuwsyms) && (s == ofdm->uw_ind_sym[u])) {
      int bits[ofdm->bps];
      if (ofdm->bps == 2) qpsk_demod(rx_syms[s], bits);
      if (ofdm->bps == 4) qam16_demod(rx_syms[s], bits, rx_amps[s]);
      if (ofdm->bps == 6) qam64_demod(rx_syms[s], bits, rx_amps[s]);
      for (int i = 0; i < ofdm->bps; i++)
        rx_uw[ofdm->bps * u + i] = bits[ofdm->bps - 1 - i];
      u++;
    }
  }

  assert(u == Nuwsyms);
}

/*
 * Pseudo-random number generator that we can implement in C with
 * identical results to Octave.  Returns an unsigned int between 0
 * and 32767.  Used for generating test frames of various lengths.
 */
void ofdm_rand(uint16_t r[], int n) { ofdm_rand_seed(r, n, 1); }

void ofdm_rand_seed(uint16_t r[], int n, uint64_t seed) {
  for (int i = 0; i < n; i++) {
    seed = (1103515245l * seed + 12345) % 32768;
    r[i] = seed;
  }
}

void ofdm_generate_payload_data_bits(uint8_t payload_data_bits[], int n) {
  uint16_t r[n];
  int i;

  ofdm_rand(r, n);

  for (i = 0; i < n; i++) {
    payload_data_bits[i] = r[i] > 16384;
  }
}

void ofdm_generate_preamble(struct OFDM *ofdm, COMP *tx_preamble, int seed) {
  // need to modify bits per packet to set up pre-amble of a few modem frames in
  // length
  struct OFDM ofdm_preamble;
  memcpy(&ofdm_preamble, ofdm, sizeof(struct OFDM));
  ofdm_preamble.np = 1;
  ofdm_preamble.bitsperpacket = ofdm_preamble.bitsperframe;
  uint16_t r[ofdm_preamble.bitsperpacket];
  ofdm_rand_seed(r, ofdm_preamble.bitsperpacket, seed);
  int preamble_bits[ofdm_preamble.bitsperpacket];
  for (int i = 0; i < ofdm_preamble.bitsperpacket; i++)
    preamble_bits[i] = r[i] > 16384;
  // ensures the signal passes through hilbert clipper unchanged
  ofdm_preamble.amp_scale = 1.0;
  ofdm_preamble.tx_bpf_en = false;
  ofdm_preamble.clip_en = false;
  ofdm_mod(&ofdm_preamble, tx_preamble, preamble_bits);
}

void ofdm_print_info(struct OFDM *ofdm) {
  char *syncmode[] = {"unsync", "autosync", "manualsync"};
  char *phase_est_bandwidth_mode[] = {"auto", "locked_high"};

  fprintf(stderr, "ofdm->tx_centre = %g\n", (double)ofdm->tx_centre);
  fprintf(stderr, "ofdm->rx_centre = %g\n", (double)ofdm->rx_centre);
  fprintf(stderr, "ofdm->fs = %g\n", (double)ofdm->fs);
  fprintf(stderr, "ofdm->ts = %g\n", (double)ofdm->ts);
  fprintf(stderr, "ofdm->rs = %g\n", (double)ofdm->rs);
  fprintf(stderr, "ofdm->tcp = %g\n", (double)ofdm->tcp);
  fprintf(stderr, "ofdm->inv_m = %g\n", (double)ofdm->inv_m);
  fprintf(stderr, "ofdm->tx_nlower = %g\n", (double)ofdm->tx_nlower);
  fprintf(stderr, "ofdm->rx_nlower = %g\n", (double)ofdm->rx_nlower);
  fprintf(stderr, "ofdm->doc = %g\n", (double)ofdm->doc);
  fprintf(stderr, "ofdm->timing_mx_thresh = %g\n",
          (double)ofdm->timing_mx_thresh);
  fprintf(stderr, "ofdm->nc = %d\n", ofdm->nc);
  fprintf(stderr, "ofdm->np = %d\n", ofdm->np);
  fprintf(stderr, "ofdm->ns = %d\n", ofdm->ns);
  fprintf(stderr, "ofdm->bps = %d\n", ofdm->bps);
  fprintf(stderr, "ofdm->m = %d\n", ofdm->m);
  fprintf(stderr, "ofdm->ncp = %d\n", ofdm->ncp);
  fprintf(stderr, "ofdm->ftwindowwidth = %d\n", ofdm->ftwindowwidth);
  fprintf(stderr, "ofdm->bitsperframe = %d\n", ofdm->bitsperframe);
  fprintf(stderr, "ofdm->bitsperpacket = %d\n", ofdm->bitsperpacket);
  fprintf(stderr, "ofdm->rowsperframe = %d\n", ofdm->rowsperframe);
  fprintf(stderr, "ofdm->samplespersymbol = %d\n", ofdm->samplespersymbol);
  fprintf(stderr, "ofdm->samplesperframe = %d\n", ofdm->samplesperframe);
  fprintf(stderr, "ofdm->max_samplesperframe = %d\n",
          ofdm->max_samplesperframe);
  fprintf(stderr, "ofdm->nrxbuf = %d\n", ofdm->nrxbuf);
  fprintf(stderr, "ofdm->ntxtbits = %d\n", ofdm->ntxtbits);
  fprintf(stderr, "ofdm->nuwbits = %d\n", ofdm->nuwbits);
  fprintf(stderr, "ofdm->foff_est_gain = %g\n", (double)ofdm->foff_est_gain);
  fprintf(stderr, "ofdm->foff_est_hz = %g\n", (double)ofdm->foff_est_hz);
  fprintf(stderr, "ofdm->timing_mx = %g\n", (double)ofdm->timing_mx);
  fprintf(stderr, "ofdm->coarse_foff_est_hz = %g\n",
          (double)ofdm->coarse_foff_est_hz);
  fprintf(stderr, "ofdm->timing_norm = %g\n", (double)ofdm->timing_norm);
  fprintf(stderr, "ofdm->mean_amp = %g\n", (double)ofdm->mean_amp);
  fprintf(stderr, "ofdm->clock_offset_counter = %d\n",
          ofdm->clock_offset_counter);
  fprintf(stderr, "ofdm->verbose = %d\n", ofdm->verbose);
  fprintf(stderr, "ofdm->sample_point = %d\n", ofdm->sample_point);
  fprintf(stderr, "ofdm->timing_est = %d\n", ofdm->timing_est);
  fprintf(stderr, "ofdm->timing_valid = %d\n", ofdm->timing_valid);
  fprintf(stderr, "ofdm->nin = %d\n", ofdm->nin);
  fprintf(stderr, "ofdm->uw_errors = %d\n", ofdm->uw_errors);
  fprintf(stderr, "ofdm->sync_counter = %d\n", ofdm->sync_counter);
  fprintf(stderr, "ofdm->frame_count = %d\n", ofdm->frame_count);
  fprintf(stderr, "ofdm->sync_start = %s\n",
          ofdm->sync_start ? "true" : "false");
  fprintf(stderr, "ofdm->sync_end = %s\n", ofdm->sync_end ? "true" : "false");
  fprintf(stderr, "ofdm->sync_mode = %s\n", syncmode[ofdm->sync_mode]);
  fprintf(stderr, "ofdm->timing_en = %s\n", ofdm->timing_en ? "true" : "false");
  fprintf(stderr, "ofdm->foff_est_en = %s\n",
          ofdm->foff_est_en ? "true" : "false");
  fprintf(stderr, "ofdm->phase_est_en = %s\n",
          ofdm->phase_est_en ? "true" : "false");
  fprintf(stderr, "ofdm->tx_bpf_en = %s\n", ofdm->tx_bpf_en ? "true" : "false");
  fprintf(stderr, "ofdm->rx_bpf_en = %s\n", ofdm->rx_bpf_en ? "true" : "false");
  fprintf(stderr, "ofdm->tx_bpf_proto_n = %d\n", ofdm->tx_bpf_proto_n);
  fprintf(stderr, "ofdm->tx_bpf_proto:\n");
  for (int i = 0; i < ofdm->tx_bpf_proto_n; i++)
    fprintf(stderr, "%f\t", ofdm->tx_bpf_proto[i]);
  fprintf(stderr, "\n");
  fprintf(stderr, "ofdm->dpsk_en = %s\n", ofdm->dpsk_en ? "true" : "false");
  fprintf(stderr, "ofdm->phase_est_bandwidth_mode = %s\n",
          phase_est_bandwidth_mode[ofdm->phase_est_bandwidth_mode]);
}

// hilbert clipper
void ofdm_clip(complex float tx[], float clip_thresh, int n) {
  complex float sam;
  float mag;
  int i;

  for (i = 0; i < n; i++) {
    sam = tx[i];
    mag = cabsf(sam);
    if (mag > clip_thresh) {
      sam *= clip_thresh / mag;
    }
    tx[i] = sam;
  }
}
