/*---------------------------------------------------------------------------*\

  FILE........: ofdm_internal.h
  AUTHORS.....: David Rowe & Steve Sampson
  DATE CREATED: June 2017

  OFDM Internal definitions.

\*---------------------------------------------------------------------------*/

/*
  Copyright (C) 2017 David Rowe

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

#ifndef OFDM_INTERNAL_H
#define OFDM_INTERNAL_H

#include <complex.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "codec2_ofdm.h"
#include "filter.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifndef M_PI
#define M_PI 3.14159265358979323846f
#endif

#define TAU (2.0f * M_PI)
#define ROT45 (M_PI / 4.0f)
#define MAX_UW_BITS 192

#define cmplx(value) (cosf(value) + sinf(value) * I)
#define cmplxconj(value) (cosf(value) + sinf(value) * -I)

/* modem state machine states */
typedef enum { search, trial, synced } State;

typedef enum {
  unsync,   /* force sync state machine to lose sync, and search for new sync */
  autosync, /* falls out of sync automatically */
  manualsync /* fall out of sync only under operator control */
} Sync;

/* phase estimator bandwidth options */

typedef enum {
  low_bw, /* can only track a narrow freq offset, but accurate         */
  high_bw /* can track wider freq offset, but less accurate at low SNR */
} PhaseEstBandwidth;

/*
 * User-defined configuration for OFDM modem.  Used to set up
 * constants at init time, e.g. for different bit rate modems.
 */

struct OFDM_CONFIG {
  float tx_centre; /* TX Centre Audio Frequency */
  float rx_centre; /* RX Centre Audio Frequency */
  float fs;        /* Sample Frequency */
  float rs;        /* Symbol Rate */
  float ts;        /* symbol duration */
  float tcp;       /* Cyclic Prefix duration */
  float timing_mx_thresh;

  int nc;      /* Number of carriers */
  int ns;      /* Number of Symbol frames */
  int np;      /* number of modem frames per packet */
  int bps;     /* Bits per Symbol */
  int txtbits; /* number of auxiliary data bits */
  int nuwbits; /* number of unique word bits */
  int bad_uw_errors;
  int ftwindowwidth;
  int edge_pilots;
  char *state_machine; /* name of sync state machine used for this mode */
  char *codename;      /* name of LDPC code used with this mode */
  uint8_t tx_uw[MAX_UW_BITS]; /* user defined unique word */
  int amp_est_mode;
  int cell_est; /* per-cell estimate: 0 off, 1/2 smooth, 3 fit paths (cell_pilot_rows) */
  bool tx_bpf_en;      /* default tx (mod) hilbert clipper BPF enable */
  bool rx_bpf_en;      /* default rx (demod) input BPF enable */
  float *tx_bpf_proto; /* low pass prototype for complex BPF */
  int tx_bpf_proto_n;  /* number of taps in low pass prototype */
  bool foff_limiter;   /* tames freq offset updates in low SNR */
  float amp_scale;     /* used to scale Tx waveform to approx FREEDV_PEAK with
                          clipper off */
  float clip_gain1;    /* gain we apply to Tx signal before clipping to control
                          PAPR*/
  float clip_gain2;    /* gain we apply to Tx signal after clipping and BBF to
                          control peak level */
  bool clip_en;
  char mode[16]; /* OFDM mode in string form */
  char *data_mode;
  float fmin;
  float fmax;
  float EsNodB; /* EsNo est used for LDPC decoder */
};

/* Metadata for one cached template spectrum (preamble or postamble) in the
 * folded acquisition path; checked on every search before reuse. */
struct ofdm_acq_cache {
  const void *src;
  int npsam;
  int nfft;
  bool valid;
};

struct OFDM {
  struct OFDM_CONFIG config;

  char mode[16]; /* mode in string form */
  /*
   * See 700D Part 4 Acquisition blog post and ofdm_dev.m routines
   * for how this was set
   */
  float timing_mx_thresh;

  int nc;
  int ns;  /* NS-1 = data symbols between pilots  */
  int bps; /* Bits per symbol */
  int m;   /* duration of each symbol in samples */
  int ncp; /* duration of CP in samples */
  int np;  /* number of modem frames per packet. In some modes we want */
  /* the total packet of data to span multiple modem frames, e.g. HF data */
  /* and/or when the FEC codeword is larger than the one */
  /* modem frame.  In other modes (e.g. 700D/2020) Np=1, ie the modem frame */
  /* is the same length as the packet/FEC frame. */
  int ftwindowwidth;
  int bitsperframe;  /* total bits in all data symbols in modem frame */
  int bitsperpacket; /* total bits in all data symbols in a packet */
  int rowsperframe;
  int samplespersymbol;
  int samplesperframe;
  int nrxbufhistory; /* extra storage at start of rxbuf to allow us to step back
                        in time */
  int nrxbufmin; /* min number of samples we need in rxbuf to process a modem
                    frame */
  int rxbufst;   /* start of rxbuf window used for demod of current rx frame */
  int pre, post; /* pre-amble and post-amble detections */
  int max_samplesperframe;
  int nuwframes;
  int nrxbuf;
  int ntxtbits; /* reserve bits/frame for aux text information */
  int nuwbits;  /* number of unique word bits used to achieve packet frame sync
                 */
  int bad_uw_errors; /* threshold for UW detection check */
  int uw_fails; /* number of times we exceeded bad_uw_errors and dropped sync */
  int edge_pilots;     /* insert pilots at 1 and Nc+2, to support low bandwidth
                          phase est */
  char *data_mode;     /* "", "streaming", "burst"  */
  int packetsperburst; /* for OFDM data modes, how many packets before we reset
                          state machine */
  int amp_est_mode;    /* amplitude estimtor algorithm */
  int cell_est;        /* channel estimate per data cell, not per carrier */
  void *cell_ifft;     /* kiss_fft_cfg for the delay search in cell_est 3 */
  int tx_bpf_proto_n;  /* number of taps in low pass prototype */
  float amp_scale;
  float clip_gain1;
  float clip_gain2;
  bool clip_en;

  float tx_centre; /* TX Center frequency */
  float rx_centre; /* RX Center frequency */
  float fs;        /* Sample rate */
  float ts;        /* Symbol cycle time */
  float rs;        /* Symbol rate */
  float tcp;       /* Cyclic prefix duration */
  float tpacket;   /* time for one packet in ms */
  float inv_m;     /* 1/m */
  float tx_nlower; /* TX lowest carrier freq */
  float rx_nlower; /* RX lowest carrier freq */
  float doc;       /* division of radian circle */

  float fmin;
  float fmax;
  float freq_search_step;  /* coarse grid step, Hz */
  float freq_search_fine;  /* fine window half-width, Hz; 0 = derive from step */

  // Pointers

  struct quisk_cfFilter *tx_bpf;
  struct quisk_cfFilter *rx_bpf;

  complex float *pilot_samples;
  complex float *rxbuf;
  complex float *pilots;
  const complex float *cell_pilots; /* RX reference in the pilots allocation */
  complex float **rx_sym;
  complex float *rx_np;
  complex float *tx_uw_syms;
  COMP *tx_preamble;
  COMP *tx_postamble;

  float *rx_amp;
  float *aphase_est_pilot_log;

  uint8_t tx_uw[MAX_UW_BITS];
  int *uw_ind;
  int *uw_ind_sym;

  // State enums
  State sync_state;
  State last_sync_state;

  // Sync enums
  Sync sync_mode;

  // Phase enums
  PhaseEstBandwidth phase_est_bandwidth;

  int phase_est_bandwidth_mode;

  // Complex
  complex float foff_metric;

  // Float
  float foff_est_gain;
  bool foff_limiter;
  float foff_est_hz;
  float timing_mx;
  float coarse_foff_est_hz;
  float timing_norm;
  float mean_amp;
  float *tx_bpf_proto;

  // Integer
  int clock_offset_counter;
  int verbose;
  int sample_point;
  int timing_est;
  int timing_valid;
  int ct_est;
  int nin;
  int uw_errors;
  int sync_counter;
  int frame_count;  /* general purpose counter of modem frames */
  int packet_count; /* data mode: number of packets received so far */
  int modem_frame;  /* increments for every modem frame in packet */

  // Boolean
  bool sync_start;
  bool sync_end;
  bool timing_en;
  bool foff_est_en;
  bool phase_est_en;
  bool tx_bpf_en;
  bool rx_bpf_en;
  bool dpsk_en;
  bool postambledetectoren; /* allows us to optionally disable the postamble
                               detector */

  char *codename;
  float EsNodB; /* EsNo est used for LDPC decoder */
  char *state_machine;

  /* --- FFT-accelerated burst acquisition search (Mercury) ---
   * The coarse timing/frequency search is a cross-correlation of the receive
   * window against the frequency-shifted preamble, and doing it by brute force
   * dominated idle RX CPU (measured 90 % of it).  Done by FFT instead; these
   * are allocated lazily on first use and sized to acq_nfft.  NULL/0 means the
   * brute-force path is in use, which is always a valid fallback. The folded
   * search shares the forward plans and workspace with the stock search. */
  void *acq_fwd;              /* forward plan for receive samples */
  void *acq_fwd2;             /* FFTW forward plan for the known template */
  void *acq_inv;              /* full-length inverse plan */
  int   acq_nfft;             /* transform length, 0 = not initialised    */
  void *acq_buf;              /* one block: a, A, b, B, C, c (6 * nfft); fold shares scratch */
  bool  acq_fft_en;           /* false forces brute force (and no fold)   */

  /* Folded-spectrum burst acquisition search (off by default), owned solely by
   * this instance.  ofdm_set_acq_fold_enable allocates only the fold's own
   * inverse transform (acq_fold_inv) and buffer (acq_fold_buf); the stock
   * transforms are allocated by the first search, and the fold is resized on
   * search if grid parameters later change. */
  bool  acq_fold_en;
  /* Cumulative completions; diagnostic only, never used for sync decisions. */
  unsigned long acq_fold_used;
  /* Cumulative declines; diagnostic only, never used for sync decisions. */
  unsigned long acq_fold_declined;
  int   acq_fold_test_fail_alloc_after;
  /* Diagnostics of the last folded search: index 0 is the preamble and index 1
   * the postamble.  Written by acq_fold_search_burst(), never read by the
   * receiver, and meaningful only when acq_fold_used advanced on that search. */
  int   acq_fold_coarse_t[2];
  float acq_fold_coarse_f[2];
  float acq_fold_coarse_mx[2];
  void *acq_fold_inv;         /* kiss_fft_cfg, inverse of length nfft/tstep */
  void *acq_fold_inv_fftw;    /* fftwf_plan on (C_fold, c_dec), FFTW builds; NULL: use acq_fold_inv */
  void *acq_fold_buf;         /* B_pre, B_post, C_fold, c_dec               */
  int   acq_fold_nfft;
  int   acq_fold_tstep;
  size_t acq_fold_inv_bytes;
  size_t acq_fold_buf_bytes;
  struct ofdm_acq_cache acq_cache_pre;
  struct ofdm_acq_cache acq_cache_post;
};

/* Prototypes */

complex float qpsk_mod(int *);
complex float qam16_mod(int *);
complex float qam64_mod(int *);
void qpsk_demod(complex float, int *);
void qam16_demod(complex float, int *, float);
void qam64_demod(complex float, int *, float);
void ofdm_txframe(struct OFDM *, complex float *, complex float[]);
void ofdm_assemble_psk_modem_packet(struct OFDM *, uint8_t[], uint8_t[],
                                    uint8_t[]);
void ofdm_assemble_psk_modem_packet_symbols(struct OFDM *, complex float[],
                                            COMP[], uint8_t[]);
void ofdm_disassemble_psk_modem_packet(struct OFDM *, complex float rx_syms[],
                                       float rx_amps[], COMP[], float[],
                                       short[]);
void ofdm_disassemble_psk_modem_packet_with_text_amps(struct OFDM *,
                                                      complex float rx_syms[],
                                                      float rx_amps[], COMP[],
                                                      float[], short[], int *);
void ofdm_extract_uw(struct OFDM *ofdm, complex float rx_syms[],
                     float rx_amps[], uint8_t rx_uw[]);
void ofdm_rand(uint16_t[], int);
void ofdm_rand_seed(uint16_t r[], int n, uint64_t seed);
void ofdm_generate_payload_data_bits(uint8_t data_bits[], int n);
void ofdm_generate_preamble(struct OFDM *ofdm, COMP *tx_preamble, int seed);
int ofdm_get_phase_est_bandwidth_mode(struct OFDM *);
void ofdm_set_phase_est_bandwidth_mode(struct OFDM *, int);
void ofdm_clip(complex float tx[], float clip_thresh, int n);
void ofdm_hilbert_clipper(struct OFDM *ofdm, complex float *tx, size_t n);
float ofdm_esno_est_calc(complex float *rx_sym, int nsym);
float ofdm_esno_est_dd(int bps, complex float *rx_sym, float *rx_amp, int nsym);
float ofdm_snr_from_esno(struct OFDM *ofdm, float EsNodB);
void ofdm_get_demod_stats(struct OFDM *ofdm, struct MODEM_STATS *stats,
                          complex float *rx_syms, int Nsymsperpacket);

/* Heap bytes held by this instance for the folded path that stock code would
 * not allocate: the fold's inverse transform and fold buffer, allocated by
 * ofdm_set_acq_fold_enable; it does not include acq_fwd/acq_inv/acq_buf, which
 * stock allocates lazily on the first search and which the folded search then
 * shares; so this is exactly what turning the switch on adds. */
size_t ofdm_acq_fold_bytes(const struct OFDM *ofdm);
/* Test seam: 0 = never fail; n > 0 = fail the n-th allocation in fold setup.
 * n counts the allocations of the folded path in the order made: 1-2 in the
 * setter (fold transform, fold buffer), then 1-3 in the first search after a
 * successful setter (acq_fwd, acq_inv, acq_buf). */
void ofdm_acq_fold_test_fail_alloc(struct OFDM *ofdm, int n);

#ifdef __cplusplus
}
#endif

#endif
