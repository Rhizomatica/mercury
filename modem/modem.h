/* HERMES Modem
 *
 * Copyright (C) 2025 Rhizomatica
 * Author: Rafael Diniz <rafael@riseup.net>
 *
 * This is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 3, or (at your option)
 * any later version.
 *
 * This software is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 *
 */


#ifndef MODEM_H
#define MODEM_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#include "freedv_api.h"
#include "modem_backend.h"

#define TAIL_TIME_US 100000 // 100 ms (in microseconds) tail time after sending data

typedef struct generic_modem {
    modem_codec_t codec;   /* active backend + instance (freedv, mfsk, ...) */
    int mode;
    size_t payload_bytes_per_modem_frame;
    void *future_extension; // Placeholder for future extensions
} generic_modem_t;

int init_modem(generic_modem_t *g_modem, int mode, int frames_per_burst, int test_mode, int freedv_verbosity);

int run_tests_tx(generic_modem_t *g_modem);

int run_tests_rx(generic_modem_t *g_modem);

int shutdown_modem(generic_modem_t *g_modem);

// always send the frame size in bytes_in
int send_modulated_data(generic_modem_t *g_modem, uint8_t *bytes_in, int frames_per_burst);

int receive_modulated_data(generic_modem_t *g_modem, uint8_t *bytes_out, size_t *nbytes_out);

// Threads
// tx to the modem the data received from the tcp socket
void *tx_thread(void *g_modem);
// rx from the modem and send to the tcp socket
void *rx_thread(void *g_modem);

// Spectrum data for UI waterfall display
// Copies the latest rx spectrum (MODEM_STATS_NSPEC floats) into out_dB.
// Returns the sample rate on success, 0 if no spectrum is available yet.
int modem_get_rx_spectrum(float *out_dB, int max_bins);

/* Same, plus the frame's sequence number.  Copying is non-destructive, so each
 * consumer keeps its own last-seen value and skips a frame it already has;
 * that is how a local UI and a remote one can both run at full rate. */
int modem_get_rx_spectrum_seq(float *out_dB, int max_bins, uint64_t *seq_out);

/* Enable/disable the spectrum FFT, both the received and the transmitted one
 * (skipped when no UI consumes it). */
void modem_set_spectrum_enabled(bool enabled);

/* Channel-busy (occupancy) detector — VARA-style "BUSY ON"/"BUSY OFF".
 * Opt-in: disabled by default.  When enabled, the RX worker classifies the
 * channel from the spectrum FFT and reports transitions to the host. */
void modem_set_busy_detect_enabled(bool enabled);
bool modem_get_busy_detect_enabled(void);
// busy_reseed_on_hop / BUSYRESEED: take a new noise floor at each scan hop
// (LISTEN OFF).  Off by default; docs/TNC.md, "Scanning hosts".
void modem_set_busy_reseed_on_hop(bool enabled);
bool modem_get_busy_reseed_on_hop(void);
void modem_set_busy_cfg(float threshold_db, float hysteresis_db,
                        uint32_t on_debounce_ms, uint32_t hang_ms);
// BUSYTHRESHOLD, BUSYHYSTERESIS, BUSYDEBOUNCE, BUSYHANG: one setting at a time while
// running; the others stay as modem_set_busy_cfg set them.
void modem_set_busy_threshold_db(float threshold_db);
float modem_get_busy_threshold_db(void);
void modem_set_busy_hysteresis_db(float hysteresis_db);
float modem_get_busy_hysteresis_db(void);
void modem_set_busy_on_debounce_ms(uint32_t on_debounce_ms);
uint32_t modem_get_busy_on_debounce_ms(void);
void modem_set_busy_hang_ms(uint32_t hang_ms);
uint32_t modem_get_busy_hang_ms(void);
/* Latched debounced occupancy state, for an optional TX-initiation gate. */
bool modem_channel_busy(void);

// TX audio gain (linear multiplier on modulator output samples).
// Default 1.0f = no change. Hot-tunable from any thread; the modulator
// reads it once per burst.  Applied with int32 saturation, so any value
// is safe — values that would overflow simply clip cleanly.
void  modem_set_tx_gain(float linear);
float modem_get_tx_gain(void);

/* Host DRIVELEVEL: MODEM_DRIVE_MIN_DB..0 dB of attenuation on everything
 * keyed: data frames below the TX gain, the tuning carrier below the level
 * TUNE set.  Returns -1 (and changes nothing) out of range. */
#define MODEM_DRIVE_MIN_DB (-30.0f)
int   modem_set_drive_db(float db);

/* TX keying delay (ms, clamped 0..2000) waited after PTT ON before audio is
 * written to the playback device. Default 10ms covers the local radio
 * relay's switch time; raise it for a slower external PTT path. */
void modem_set_tx_delay_ms(int delay_ms);
int  modem_get_tx_delay_ms(void);

/* Automatic notch for steady carriers on the captured audio, before every
 * decoder: a line that stays on one frequency for a second is measured and
 * removed with a 6 Hz notch, up to four at a time.  false = off (the
 * default).  Takes effect when the receive thread starts.  MERCURY_NOTCH=1
 * overrides it. */
void modem_set_rx_notch(bool on);

/* Impulse noise blanker on the captured audio (modem/rx_blanker.c,
 * docs/RX-BLANKER-FINDINGS.md), off by default; the decoders get the audio
 * 25 ms later when on.  Takes effect when the receive thread starts.
 * MERCURY_NB=1 overrides it. */
void modem_set_rx_blanker(bool on);
/* Receive diversity (#532, docs/RX-DIVERSITY.md): decode an extra receiver's
 * audio -- raw S16LE over UDP, as GQRX sends it -- alongside the main radio,
 * and deliver whichever copy of a frame decodes first.  delay_ms is how far
 * behind the main radio that receiver is assumed to be until a frame both
 * decoded measures it.  Call before the modem starts; enabled = false (the
 * default) leaves reception exactly as it is. */
void modem_set_diversity(bool enabled, const char *udp_bind, int udp_port,
                         int sample_rate, int channels, int delay_ms);
/* The extra receiver's input: rtp = false keeps the raw UDP input above;
 * true reads RTP (S16BE, as ka9q-radio sends a channel and -x rtp speaks) from group (multicast
 * or unicast, numeric or a name) on port, joined on iface ("" = the
 * system's choice), from ssrc only (0 = the first sender heard).  Before
 * the RX thread starts, as modem_set_diversity. */
void modem_set_diversity_rtp(bool rtp, const char *group, const char *iface, int port,
                             uint32_t ssrc);

// Most recent TX burst peak amplitude in dBFS (0 dBFS = INT32 full-scale,
// i.e. the clip ceiling).  Measured post-gain but pre-saturation, once per
// burst, so a return value above 0 dBFS means the burst clipped by that many
// dB.  Returns -120.0f when no TX has occurred yet or the last burst was
// silent.
float modem_get_tx_peak_dbfs(void);

// The carrier offset the last frame decoded arrived at, in Hz (positive: above
// nominal), and how long ago that was.  False until a decoder has measured
// one.  Either pointer may be NULL.
bool modem_get_rx_freq_offset(float *hz, uint64_t *age_ms);

// --- ATU tuning carrier (host "TUNE" command) ---
// Key the transmitter and emit a steady ~1 kHz tone so an antenna tuner can
// find a match, VARA-style. `dbfs` is the absolute level at the sound card in
// dBFS and must be in [-60, 0]; the modulator TX gain is deliberately NOT
// applied, so "TUNE -15" really is -15 dBFS.
//
// The carrier ALWAYS stops on its own after a hard safety deadline (see
// MODEM_TUNE_MAX_S in modem.c) even if the host never sends TUNE OFF, dies, or
// drops the control socket — nothing else bounds a keyed carrier. Re-issuing
// while tuning retunes the level and restarts that deadline.
//
// Returns 0 on success, -1 if the level is out of range, -2 if a link is up or
// a burst is in flight (the two never key together), -3 if the thread failed.
/* Idle ("listen") payload mode -- the payload mode the station sits on while
 * no ARQ session is up, which decides the broadcast frames it can hear and
 * send.  Seeded from -m at startup; changeable at runtime only while the ARQ
 * link is idle, and only to a pooled payload mode (DATAC1/3/4/15/17/QAM16C2).
 *
 * This does NOT affect a later ARQ connection: every session-start path resets
 * the mode ladder to DATAC15, so an inbound CALL cannot inherit this mode. */
#define MODEM_LISTEN_MODE_BAD   (-1)  /* not a runtime-switchable payload mode */
#define MODEM_LISTEN_MODE_BUSY  (-2)  /* an ARQ session is up; ladder owns mode */
int    modem_set_listen_mode(int mode);
int    modem_get_listen_mode(void);
/* Can the listen mode be set to this mode at runtime (MODE)? */
bool   modem_listen_mode_switchable(int mode);
size_t modem_get_broadcast_frame_size(void);

/* A station message (PACKET_TYPE_STATION, the beacon), sent once on `mode`
 * rather than the listen mode: zero-padded to that mode's frame, held while
 * an ARQ session is up or a carousel sends, and keyed when no decoder is on a
 * frame (as a DISCONNECT is: at most ~10 s of waiting).  `mode` is DATAC16
 * or one MODE accepts.  0 queued; MODEM_BEACON_BAD for the mode, a frame
 * that is not a station message or does not fit; MODEM_BEACON_FULL while
 * MODEM_BEACON_QUEUE are waiting.  The bytes are copied. */
#define MODEM_BEACON_BAD   (-1)
#define MODEM_BEACON_FULL  (-2)
#define MODEM_BEACON_QUEUE 4
int    modem_beacon_send(const uint8_t *frame, size_t len, int mode);
bool   modem_beacon_mode_ok(int mode);

int   modem_tune_start(float dbfs);
// Stop the carrier and unkey. Safe to call when not tuning; blocks until the
// tuning thread has unkeyed.
void  modem_tune_stop(void);
// True while the carrier is keyed.
bool  modem_tune_active(void);
// Most recently requested tuning level in dBFS (what "TUNE ?" reports).
float modem_tune_level_dbfs(void);

// Monitor mode: decode EVERY Mercury mode in parallel and report each decoded
// frame to the host as a "MONITOR ..." line on the control port.  Passive by
// design -- the monitor decoders are separate instances that never feed the
// ARQ FSM, so nothing is acknowledged and the transmitter is never keyed on
// account of a monitored frame.
void modem_set_monitor_enabled(bool enabled);
bool modem_get_monitor_enabled(void);

// The host may have moved the radio to another channel (a scanner's LISTEN
// OFF): the busy detector takes its noise floor afresh there instead of
// carrying the last channel's (docs/TNC.md, "Scanning hosts").  Callers make
// it only with modem_get_busy_reseed_on_hop().
void modem_busy_channel_changed(void);

// True when a CALL decoder (DATAC16 or an MFSK call listener) has locked onto
// a frame it has not decoded yet: *mode_name names the mode, *for_ms how long
// the lock has lasted.  A LISTEN OFF with no session after it drops it (all
// three decoders are flushed).  Diagnostic only; a lock can be noise.
bool modem_rx_frame_in_flight(const char **mode_name, uint64_t *for_ms);

#endif // MODEM_H
