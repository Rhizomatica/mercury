/*---------------------------------------------------------------------------*\

  FILE........: freedv_api.h
  AUTHOR......: David Rowe
  DATE CREATED: August 2014

  Library of API functions that implement the FreeDV API, useful for
  embedding FreeDV in other programs.  Please see:

  1. README_freedv.md
  2. Notes on function use in freedv_api.c
  3. Simple demo programs in the "demo" directory
  4. The full featured command line freedv_tx.c and freedv_rx.c programs

\*---------------------------------------------------------------------------*/

/*
  Copyright (C) 2014 David Rowe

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

#ifndef __FREEDV_API__
#define __FREEDV_API__

#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>
// This declares a single-precision (float) complex number
#include "comp.h"

#ifdef __cplusplus
extern "C" {
#endif

// available speech modes
#define FREEDV_MODE_1600 0
#define FREEDV_MODE_2400A 3
#define FREEDV_MODE_2400B 4
#define FREEDV_MODE_800XA 5
#define FREEDV_MODE_700C 6
#define FREEDV_MODE_700D 7
#define FREEDV_MODE_700E 13
#define FREEDV_MODE_2020 8
#define FREEDV_MODE_2020B 16

// available data modes
#define FREEDV_MODE_FSK_LDPC 9
#define FREEDV_MODE_DATAC1 10
#define FREEDV_MODE_DATAC3 12
#define FREEDV_MODE_DATAC0 14
#define FREEDV_MODE_DATAC4 18
#define FREEDV_MODE_DATAC13 19
#define FREEDV_MODE_DATAC14 20
#define FREEDV_MODE_DATA_CUSTOM 21
// Mercury custom modes (not in upstream codec2)
#define FREEDV_MODE_DATAC15 22
#define FREEDV_MODE_DATAC16 23
#define FREEDV_MODE_DATAC17 24
// Ported from the Rhizomatica codec2 fork (enum renumbered: the fork
// uses 22, which collides with FREEDV_MODE_DATAC15 here)
#define FREEDV_MODE_QAM16C2 25
// Mercury 2.0: BW2750's wide top rungs and BW500's narrow rungs
#define FREEDV_MODE_DATAC17W 26
#define FREEDV_MODE_QAM16C2W 27
#define FREEDV_MODE_DATAN1 28
#define FREEDV_MODE_QAM16N1 29
#define FREEDV_MODE_QAM16N2 30
// Mercury 2.0: rung 7, 64-QAM on QAM16C2's and QAM16C2W's geometries
#define FREEDV_MODE_QAM64C2 31
#define FREEDV_MODE_QAM64C2W 32

// Sample rates used
#define FREEDV_FS_8000 8000
#define FREEDV_FS_16000 16000

// peak (complex) sample value from Tx modulator
#define FREEDV_PEAK 16384

// Return code flags for freedv_get_rx_status() function
#define FREEDV_RX_TRIAL_SYNC 0x1  // demodulator has trial sync
#define FREEDV_RX_SYNC 0x2        // demodulator has sync
#define FREEDV_RX_BITS 0x4        // data bits have been returned
#define FREEDV_RX_BIT_ERRORS \
  0x8  // FEC may not have corrected all bit errors (not all parity checks OK)

// optional operator control of OFDM modem state machine
#define FREEDV_SYNC_UNSYNC \
  0  // force sync state machine to lose sync, and search for new sync
#define FREEDV_SYNC_AUTO 1    // falls out of sync automatically
#define FREEDV_SYNC_MANUAL 2  // fall out of sync only under operator control

#define FREEDV_VARICODE_MAX_BITS 12  // max bits for each ASCII character

// These macros allow us to disable unwanted modes at compile tine, for example
// to save memory on embedded systems or the remove need to link other
// libraries. By default we enable all modes.  Disable during compile time e.g
// -DFREEDV_MODE_1600_EN=0 will enable all but FreeDV 1600.  Or the other way
// round -DFREEDV_MODE_EN_DEFAULT=0 -DFREEDV_MODE_1600_EN=1 will enable only
// FreeDV 1600

#ifndef FREEDV_MODE_EN_DEFAULT
#define FREEDV_MODE_EN_DEFAULT 1
#endif

#if !defined(FREEDV_MODE_1600_EN)
#define FREEDV_MODE_1600_EN FREEDV_MODE_EN_DEFAULT
#endif
#if !defined(FREEDV_MODE_700C_EN)
#define FREEDV_MODE_700C_EN FREEDV_MODE_EN_DEFAULT
#endif
#if !defined(FREEDV_MODE_700D_EN)
#define FREEDV_MODE_700D_EN FREEDV_MODE_EN_DEFAULT
#endif
#if !defined(FREEDV_MODE_700E_EN)
#define FREEDV_MODE_700E_EN FREEDV_MODE_EN_DEFAULT
#endif
#if !defined(FREEDV_MODE_2400A_EN)
#define FREEDV_MODE_2400A_EN FREEDV_MODE_EN_DEFAULT
#endif
#if !defined(FREEDV_MODE_2400B_EN)
#define FREEDV_MODE_2400B_EN FREEDV_MODE_EN_DEFAULT
#endif
#if !defined(FREEDV_MODE_800XA_EN)
#define FREEDV_MODE_800XA_EN FREEDV_MODE_EN_DEFAULT
#endif
#if !defined(FREEDV_MODE_2020_EN)
#define FREEDV_MODE_2020_EN FREEDV_MODE_EN_DEFAULT
#endif
#if !defined(FREEDV_MODE_2020B_EN)
#define FREEDV_MODE_2020B_EN FREEDV_MODE_EN_DEFAULT
#endif
#if !defined(FREEDV_MODE_FSK_LDPC_EN)
#define FREEDV_MODE_FSK_LDPC_EN FREEDV_MODE_EN_DEFAULT
#endif
#if !defined(FREEDV_MODE_DATAC0_EN)
#define FREEDV_MODE_DATAC0_EN FREEDV_MODE_EN_DEFAULT
#endif
#if !defined(FREEDV_MODE_DATAC1_EN)
#define FREEDV_MODE_DATAC1_EN FREEDV_MODE_EN_DEFAULT
#endif
#if !defined(FREEDV_MODE_DATAC3_EN)
#define FREEDV_MODE_DATAC3_EN FREEDV_MODE_EN_DEFAULT
#endif
#if !defined(FREEDV_MODE_DATAC4_EN)
#define FREEDV_MODE_DATAC4_EN FREEDV_MODE_EN_DEFAULT
#endif
#if !defined(FREEDV_MODE_DATAC13_EN)
#define FREEDV_MODE_DATAC13_EN FREEDV_MODE_EN_DEFAULT
#endif
#if !defined(FREEDV_MODE_DATAC14_EN)
#define FREEDV_MODE_DATAC14_EN FREEDV_MODE_EN_DEFAULT
#endif
#if !defined(FREEDV_MODE_DATA_CUSTOM_EN)
#define FREEDV_MODE_DATA_CUSTOM_EN FREEDV_MODE_EN_DEFAULT
#endif
#if !defined(FREEDV_MODE_DATAC15_EN)
#define FREEDV_MODE_DATAC15_EN FREEDV_MODE_EN_DEFAULT
#endif
#if !defined(FREEDV_MODE_DATAC16_EN)
#define FREEDV_MODE_DATAC16_EN FREEDV_MODE_EN_DEFAULT
#endif
#if !defined(FREEDV_MODE_DATAC17_EN)
#define FREEDV_MODE_DATAC17_EN FREEDV_MODE_EN_DEFAULT
#endif
#if !defined(FREEDV_MODE_QAM16C2_EN)
#define FREEDV_MODE_QAM16C2_EN FREEDV_MODE_EN_DEFAULT
#endif
#if !defined(FREEDV_MODE_DATAC17W_EN)
#define FREEDV_MODE_DATAC17W_EN FREEDV_MODE_EN_DEFAULT
#endif
#if !defined(FREEDV_MODE_QAM16C2W_EN)
#define FREEDV_MODE_QAM16C2W_EN FREEDV_MODE_EN_DEFAULT
#endif
#if !defined(FREEDV_MODE_DATAN1_EN)
#define FREEDV_MODE_DATAN1_EN FREEDV_MODE_EN_DEFAULT
#endif
#if !defined(FREEDV_MODE_QAM16N1_EN)
#define FREEDV_MODE_QAM16N1_EN FREEDV_MODE_EN_DEFAULT
#endif
#if !defined(FREEDV_MODE_QAM16N2_EN)
#define FREEDV_MODE_QAM16N2_EN FREEDV_MODE_EN_DEFAULT
#endif
#if !defined(FREEDV_MODE_QAM64C2_EN)
#define FREEDV_MODE_QAM64C2_EN FREEDV_MODE_EN_DEFAULT
#endif
#if !defined(FREEDV_MODE_QAM64C2W_EN)
#define FREEDV_MODE_QAM64C2W_EN FREEDV_MODE_EN_DEFAULT
#endif

#define FDV_MODE_ACTIVE(mode_name, var) \
  ((mode_name##_EN) == 0 ? 0 : (var) == mode_name)

// struct that hold state information for one freedv instance
struct freedv;

// Some modes allow extra configuration parameters
struct freedv_advanced {
  int interleave_frames;  // now unused but remains to prevent breaking API for
                          // legacy apps

  // parameters for FREEDV_MODE_FSK_LDPC
  int M;             // 2 or 4 FSK
  int Rs;            // Symbol rate Hz
  int Fs;            // Sample rate Hz
  int first_tone;    // Freq of first tone Hz
  int tone_spacing;  // Spacing between tones Hz
  char *codename;    // LDPC codename, from codes listed in ldpc_codes.c

  // parameters for FREEDV_MODE_DATA_CUSTOM
  void *config;  // ptr to struct OFDM_CONFIG
};

// Called when text message char is decoded
typedef void (*freedv_callback_rx)(void *, char);
// Called when new text message char is needed
typedef char (*freedv_callback_tx)(void *);
typedef void (*freedv_calback_error_pattern)(void *error_pattern_callback_state,
                                             short error_pattern[],
                                             int sz_error_pattern);

// Protocol bits are packed MSB-first
// Called when a frame containing protocol data is decoded
typedef void (*freedv_callback_protorx)(void *, char *);
// Called when a frame containing protocol data is to be sent
typedef void (*freedv_callback_prototx)(void *, char *);

// Data packet callbacks
// Called when a packet has been received
typedef void (*freedv_callback_datarx)(void *, unsigned char *packet,
                                       size_t size);
// Called when a new packet can be send
typedef void (*freedv_callback_datatx)(void *, unsigned char *packet,
                                       size_t *size);

/*---------------------------------------------------------------------------*\

                                 FreeDV API functions

\*---------------------------------------------------------------------------*/

// open, close ----------------------------------------------------------------

struct freedv *freedv_open_advanced(int mode, struct freedv_advanced *adv);
struct freedv *freedv_open(int mode);
void freedv_close(struct freedv *freedv);

// Transmit -------------------------------------------------------------------

void freedv_tx(struct freedv *freedv, short mod_out[], short speech_in[]);
void freedv_comptx(struct freedv *freedv, COMP mod_out[], short speech_in[]);
void freedv_datatx(struct freedv *f, short mod_out[]);
int freedv_data_ntxframes(struct freedv *freedv);
void freedv_rawdatatx(struct freedv *f, short mod_out[],
                      unsigned char *packed_payload_bits);
void freedv_rawdatacomptx(struct freedv *f, COMP mod_out[],
                          unsigned char *packed_payload_bits);
int freedv_rawdatapreambletx(struct freedv *f, short mod_out[]);
int freedv_rawdatapreamblecomptx(struct freedv *f, COMP mod_out[]);
int freedv_rawdatapostambletx(struct freedv *f, short mod_out[]);
int freedv_rawdatapostamblecomptx(struct freedv *f, COMP mod_out[]);

// Receive -------------------------------------------------------------------

int freedv_nin(struct freedv *freedv);
int freedv_rx(struct freedv *freedv, short speech_out[], short demod_in[]);
int freedv_shortrx(struct freedv *freedv, short speech_out[], short demod_in[],
                   float gain);
int freedv_floatrx(struct freedv *freedv, short speech_out[], float demod_in[]);
int freedv_comprx(struct freedv *freedv, short speech_out[], COMP demod_in[]);
int freedv_rawdatarx(struct freedv *freedv, unsigned char *packed_payload_bits,
                     short demod_in[]);
int freedv_rawdatacomprx(struct freedv *freedv,
                         unsigned char *packed_payload_bits, COMP demod_in[]);

// Helper functions
// -------------------------------------------------------------------

int freedv_codec_frames_from_rawdata(struct freedv *freedv,
                                     unsigned char *codec_frames,
                                     unsigned char *rawdata);
int freedv_rawdata_from_codec_frames(struct freedv *freedv,
                                     unsigned char *rawdata,
                                     unsigned char *codec_frames);
unsigned short freedv_gen_crc16(unsigned char *bytes, int nbytes);

/* OFDM burst acquisition: enable/disable the FFT-accelerated joint
 * timing/frequency search (default enabled).  Both paths select the same
 * argmax; exposed so the two can be compared and so a station can fall back. */
void freedv_set_acq_fft_enable(struct freedv *freedv, bool val);
/* Acquisition tuning knobs for bench sweeps (utils/acq_tuning_sweep.c):
 * the preamble-correlation acceptance threshold and the unique-word error
 * budget.  Per-mode defaults are in ofdm_mode.c; changing them at runtime
 * changes acquisition behaviour only, not the on-air frame format.  The
 * getters report the LIVE values, so a tool can print what it actually
 * measured with instead of restating ofdm_mode.c. */
void freedv_set_timing_mx_thresh(struct freedv *freedv, float val);
void freedv_set_bad_uw_errors(struct freedv *freedv, int val);
float freedv_get_timing_mx_thresh(struct freedv *freedv);
int freedv_get_bad_uw_errors(struct freedv *freedv);
/* Acquisition telemetry, for the offset study (utils/offset_acq_sweep.c):
 * the metric the acceptance threshold sees, the coarse frequency estimate
 * (grid hypothesis plus its refinement) and the tracked estimate.  Read-only
 * -- no behaviour changes. */
float freedv_get_timing_mx(struct freedv *freedv);
float freedv_get_coarse_foff_est(struct freedv *freedv);
float freedv_get_foff_est(struct freedv *freedv);
/* The span of the coarse frequency search (stock +-50 Hz): how far from the
 * nominal carrier the acquisition can capture a mistuned carrier.  Wider
 * costs one correlation pass per 5 Hz of span, so this is bench-facing for
 * the offset study. */
void freedv_set_freq_search_range(struct freedv *freedv, float fmin, float fmax);
/* The coarse grid's step (Hz) and the fine stage's half-width (Hz). */
void freedv_set_freq_search_step(struct freedv *freedv, float hz);
void freedv_set_freq_search_fine(struct freedv *freedv, float hz);
/* TX peak config for the OFDM Hilbert clipper, as one call (the four
 * parameters only make sense together).  Changes the transmitted
 * waveform's PAPR only; the receiver is untouched.  Bench-facing, for
 * utils/qam16_papr_sweep.c. */
void freedv_set_tx_clip_config(struct freedv *freedv, bool clip_en,
                               float gain1, float gain2, float amp_scale);
void freedv_pack(unsigned char *bytes, unsigned char *bits, int nbits);
void freedv_unpack(unsigned char *bits, unsigned char *bytes, int nbits);
unsigned short freedv_crc16_unpacked(unsigned char *bits, int nbits);
int freedv_check_crc16_unpacked(unsigned char *unpacked_bits, int nbits);

// Set parameters ------------------------------------------------------------

void freedv_set_callback_txt(struct freedv *freedv, freedv_callback_rx rx,
                             freedv_callback_tx tx, void *callback_state);
void freedv_set_callback_protocol(struct freedv *freedv,
                                  freedv_callback_protorx rx,
                                  freedv_callback_prototx tx,
                                  void *callback_state);
void freedv_set_callback_data(struct freedv *freedv,
                              freedv_callback_datarx datarx,
                              freedv_callback_datatx datatx,
                              void *callback_state);
void freedv_set_test_frames(struct freedv *freedv, int test_frames);
void freedv_set_harq(struct freedv *freedv, int enable);
void freedv_harq_reset(struct freedv *freedv);
/* Data-frame CRC16 seed: TX side XORs the CRC with it (freedv_gen_crc16 ^
 * seed); RX accepts only seeded frames, plus plain ones if accept_plain.
 * seed 0 restores the plain CRC. */
void freedv_set_crc_seed(struct freedv *freedv, uint16_t seed, int accept_plain);
int freedv_get_rx_crc_seeded(struct freedv *freedv);
/* The OFDM demodulator's carrier offset estimate, Hz (positive: the signal
 * is above nominal); returns 0, *hz untouched, for a mode that is not OFDM. */
int freedv_get_freq_offset(struct freedv *freedv, float *hz);
int freedv_crc16_class(struct freedv *freedv, unsigned char *unpacked_bits, int nbits);
void freedv_set_test_frames_diversity(struct freedv *freedv,
                                      int test_frames_diversity);
void freedv_set_smooth_symbols(struct freedv *freedv, int smooth_symbols);
void freedv_set_squelch_en(struct freedv *freedv, bool squelch_en);
void freedv_set_snr_squelch_thresh(struct freedv *freedv,
                                   float snr_squelch_thresh);
void freedv_set_clip(struct freedv *freedv, bool val);
void freedv_set_total_bit_errors(struct freedv *freedv, int val);
void freedv_set_total_bits(struct freedv *freedv, int val);
void freedv_set_total_bit_errors_coded(struct freedv *freedv, int val);
void freedv_set_total_bits_coded(struct freedv *freedv, int val);
void freedv_set_total_packets(struct freedv *freedv, int val);
void freedv_set_total_packet_errors(struct freedv *freedv, int val);
void freedv_set_callback_error_pattern(struct freedv *freedv,
                                       freedv_calback_error_pattern cb,
                                       void *state);
void freedv_set_varicode_code_num(struct freedv *freedv, int val);
void freedv_set_data_header(struct freedv *freedv, unsigned char *header);
void freedv_set_carrier_ampl(struct freedv *freedv, int c, float ampl);
void freedv_set_sync(struct freedv *freedv, int sync_cmd);
void freedv_set_verbose(struct freedv *freedv, int verbosity);
void freedv_set_tx_bpf(struct freedv *freedv, int val);
void freedv_set_tx_amp(struct freedv *freedv, float amp);
void freedv_set_ext_vco(struct freedv *f, int val);
void freedv_set_phase_est_bandwidth_mode(struct freedv *f, int val);
void freedv_set_eq(struct freedv *f, bool val);
void freedv_set_frames_per_burst(struct freedv *f, int framesperburst);
int freedv_get_frames_per_burst(struct freedv *freedv);
void freedv_passthrough_gain(struct freedv *f, float g);
int freedv_set_tuning_range(struct freedv *freedv, float val_fmin,
                            float val_fmax);

// Get parameters
// -------------------------------------------------------------------------

struct MODEM_STATS;

int freedv_get_version(void);
char *freedv_get_hash(void);
int freedv_get_mode(struct freedv *freedv);
void freedv_get_modem_stats(struct freedv *freedv, int *sync, float *snr_est);
void freedv_get_modem_extended_stats(struct freedv *freedv,
                                     struct MODEM_STATS *stats);
int freedv_get_test_frames(struct freedv *freedv);

int freedv_get_speech_sample_rate(struct freedv *freedv);
int freedv_get_n_speech_samples(struct freedv *freedv);
int freedv_get_n_max_speech_samples(struct freedv *freedv);

int freedv_get_modem_sample_rate(struct freedv *freedv);
int freedv_get_modem_symbol_rate(struct freedv *freedv);
int freedv_get_n_max_modem_samples(struct freedv *freedv);
int freedv_get_n_nom_modem_samples(struct freedv *freedv);
int freedv_get_n_tx_modem_samples(struct freedv *freedv);
int freedv_get_n_tx_preamble_modem_samples(struct freedv *freedv);
int freedv_get_n_tx_postamble_modem_samples(struct freedv *freedv);

// bit error rate stats
int freedv_get_total_bits(struct freedv *freedv);
int freedv_get_total_bit_errors(struct freedv *freedv);
int freedv_get_total_bits_coded(struct freedv *freedv);
int freedv_get_total_bit_errors_coded(struct freedv *freedv);
int freedv_get_total_packets(struct freedv *freedv);
int freedv_get_total_packet_errors(struct freedv *freedv);

int freedv_get_rx_status(struct freedv *freedv);
void freedv_get_fsk_S_and_N(struct freedv *freedv, float *S, float *N);

int freedv_get_sync(struct freedv *freedv);
int freedv_get_sync_interleaver(struct freedv *freedv);

// access to speech codec states
struct FSK *freedv_get_fsk(struct freedv *f);
struct CODEC2 *freedv_get_codec2(struct freedv *freedv);

int freedv_get_bits_per_codec_frame(struct freedv *freedv);
int freedv_get_bits_per_modem_frame(struct freedv *freedv);
int freedv_get_sz_error_pattern(struct freedv *freedv);
int freedv_get_protocol_bits(struct freedv *freedv);

// dump OFDM modem config
void freedv_ofdm_print_info(struct freedv *freedv);
float freedv_get_modem_bandwidth_hz(struct freedv *freedv);

/* Stop an LDPC decode that is going nowhere: once 15 iterations have run,
 * the count of satisfied parity checks has not improved for 10 and sits
 * below 70 %, the decode is abandoned instead of running to its iteration
 * limit.  That limit is where the time of a frame that fails goes.  Applies
 * to every decode of this instance, but only on DATAC1's code
 * (H_4096_8192_3d); on any other code the flag changes nothing.  0 = off
 * (the default): every decode runs as it always has.
 * docs/LDPC-EARLY-STOP-FINDINGS.md. */
void freedv_set_ldpc_early_stop(struct freedv *freedv, int on);
int freedv_get_ldpc_early_stop(struct freedv *freedv);
/* The flat-array LDPC decoder with its SIMD kernels: the same decoded bits,
 * iteration counts and parity counts as the stock decoder, less CPU
 * (docs/LDPC-FAST-FINDINGS.md).  0 = off (default).  Set it before the
 * instance receives: on builds the decoder, off frees it.  The get returns
 * 1 only when the instance really decodes with it.  The setter returns 1
 * when this instance now has the flat decoder, and 0 otherwise (including
 * NULL or an instance without LDPC). */
int freedv_set_ldpc_fast(struct freedv *freedv, int on);
int freedv_get_ldpc_fast(struct freedv *freedv);
/* The flat decoder's kernel name, or NULL when no flat decoder is attached. */
const char *freedv_get_ldpc_fast_kernel(struct freedv *f);
/* Whether this instance has an LDPC decoder, independently of which decoder
 * is selected. */
int freedv_get_ldpc_present(struct freedv *f);
/* Decodes that decoder has run for this instance since it was built. */
long freedv_get_ldpc_fast_decodes(struct freedv *freedv);

#ifdef __cplusplus
}
#endif

#endif  //__FREEDV_API__
