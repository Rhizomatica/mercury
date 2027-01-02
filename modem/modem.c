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


#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <stdint.h>
#include <time.h>
#include <stdatomic.h>
#include <math.h>
#include <limits.h>

#include "modem.h"
#include "rx_inflight.h"
#include "rx_metrics.h"
#include "ring_buffer_posix.h"
#include "framer.h"
#include "arq.h"
#include "arq_trace.h"
#include "monitor_frame.h"
#include "../datalink_arq/arq_modem.h"
#include "../datalink_arq/arq_protocol.h"
#include "tcp_interfaces.h"
#include "../datalink_broadcast/bcast_status.h"
#include "../datalink_broadcast/kiss.h"     /* MAX_PAYLOAD */
#include "channel_busy.h"
#include "rx_notch.h"
#include "rx_blanker.h"
#include "tx_pacing.h"
#include "gw_beacon.h"
#include "station_id.h"
#include "radio_io.h"
#include "freedv_api.h"
#include "modem_freedv.h"
#include "modem_mfsk.h"
#include "modem_psk.h"
#include "modem_ctl.h"
#include "mfsk/mfsk.h"          /* NAV header classes */
#include "fsk.h"
#include "ldpc_codes.h"
#include "ofdm_internal.h"
#include "hermes_log.h"
#include "virtual_clock.h"
#include "rx_diversity.h"
#include "../audioio/rx_extra.h"
#include "../datalink_arq/carousel.h"   /* car_decode_bound_ms: when a frame is answered */

#include "defines_modem.h"

/* Here we read and write from the input and output buffers which are connected */
/* to the radio dsp paths. */

/* The buffers can be connected to an external software (eg. sbitx_controller)  */
/* or to the audioio subsystem which connects to a sound card. */

/* Must match the definition in common/mercury_engine.c: _Atomic, not
 * volatile.  This global is written from the termination signal handler and
 * polled by every worker loop; volatile orders nothing between threads, and
 * declaring the same object differently in different translation units is
 * undefined behaviour on top of that.  Plain assignment and test still work. */
extern _Atomic bool mercury_stop;

extern cbuf_handle_t capture_buffer;
extern cbuf_handle_t playback_buffer;

extern char *freedv_mode_names[];

cbuf_handle_t data_tx_buffer_arq;
cbuf_handle_t data_tx_buffer_arq_control;
cbuf_handle_t data_rx_buffer_arq;

cbuf_handle_t data_tx_buffer_broadcast;
cbuf_handle_t data_rx_buffer_broadcast;

pthread_t tx_thread_tid, rx_thread_tid;
/* Two lock domains over the FreeDV mode pool.  They were one global mutex,
 * which was correct but held across freedv_rawdatarx() -- so the control and
 * payload decoders serialised on it even though they always hold DIFFERENT
 * instances (control is DATAC16; the payload ladder is DATAC15/4/3/1/17/
 * QAM16C2 and never includes it).  On an idle receiver that search is ~90 % of
 * RX CPU (issue #162), so serialising it wasted a core on a multicore host.
 *
 *   modem_pool_lock  - the pool table itself (built in init_modem, torn down
 *                      in shutdown_modem) and the "which instance is active"
 *                      fields g_modem->{freedv,mode,payload_bytes_per_modem_
 *                      frame}.  Short sections; never held across a modem call.
 *
 *   modem_inst_lock[] - one per pooled instance, guarding USE of that instance
 *                      (rawdatarx / rawdatatx / nin / stats).  Two decoders on
 *                      different modes never contend.  TX contends only with a
 *                      decoder holding the same mode, and only while keyed --
 *                      strictly less than before, when TX blocked both.
 *
 * Order, where both are needed: pool first, then instance.  Never the reverse.
 * Pooled instances are created once and live until shutdown, so a pointer read
 * under the pool lock stays valid after that lock is dropped. */
static pthread_mutex_t modem_pool_lock = PTHREAD_MUTEX_INITIALIZER;

/* One lock per pool slot, indexed the same way the pool array is.  The pool is
 * a generic slot array now (any backend, not just freedv), so the lock a codec
 * belongs to is found by its context pointer rather than by naming the mode. */
#define MODEM_POOL_MAX 22   /* the BW2300 ladder, control, floors, the 2.0 BW500/BW2750 rungs,
                             * MFSK2K, PSK3, the short control frame, 64-QAM's two rung-7
                             * modes and the two short connect frames: 22, full -- the next mode needs this raised (and a
                             * lock initializer below), or the build fails on the
                             * _Static_assert in init_mode_pool_locked */
static pthread_mutex_t modem_inst_lock[MODEM_POOL_MAX] = {
    PTHREAD_MUTEX_INITIALIZER, PTHREAD_MUTEX_INITIALIZER,
    PTHREAD_MUTEX_INITIALIZER, PTHREAD_MUTEX_INITIALIZER,
    PTHREAD_MUTEX_INITIALIZER, PTHREAD_MUTEX_INITIALIZER,
    PTHREAD_MUTEX_INITIALIZER, PTHREAD_MUTEX_INITIALIZER,
    PTHREAD_MUTEX_INITIALIZER, PTHREAD_MUTEX_INITIALIZER,
    PTHREAD_MUTEX_INITIALIZER, PTHREAD_MUTEX_INITIALIZER,
    PTHREAD_MUTEX_INITIALIZER, PTHREAD_MUTEX_INITIALIZER,
    PTHREAD_MUTEX_INITIALIZER, PTHREAD_MUTEX_INITIALIZER,
    PTHREAD_MUTEX_INITIALIZER, PTHREAD_MUTEX_INITIALIZER,
    PTHREAD_MUTEX_INITIALIZER, PTHREAD_MUTEX_INITIALIZER,
    PTHREAD_MUTEX_INITIALIZER, PTHREAD_MUTEX_INITIALIZER,
};
_Static_assert(sizeof(modem_inst_lock) / sizeof(modem_inst_lock[0]) == MODEM_POOL_MAX,
               "one lock per pool slot");
/* Anything not in the pool (test doubles, a mode opened ad hoc) shares this
 * one: correct, just not parallel. */
static pthread_mutex_t modem_inst_lock_other = PTHREAD_MUTEX_INITIALIZER;

static pthread_mutex_t *modem_inst_lock_for(void *ctx);
static void modem_apply_crc_seed(uint16_t seed);
static uint64_t modem_freedv_epoch = 1;
static uint64_t modem_last_switch_ms = 0;
static bool modem_owns_radio_buffers = false;
/* Expected broadcast payload size, and the operator-selected idle ("listen")
 * mode it belongs to.  Both are written by the control-port thread via
 * modem_set_listen_mode() and read by the modem RX thread (the broadcast frame
 * size filter) and the TX thread (the pure-broadcast mode pin), so they are
 * _Atomic: a plain size_t would be a data race, the same class as the
 * unsynchronized g_sess access behind the on-air handshake freeze. */
static _Atomic size_t broadcast_frame_size = 0;
static _Atomic int    modem_listen_mode    = -1;
/* Monitor mode (passive decode of every pooled mode).  Toggled by the TNC
 * MONITOR ON/OFF command; the RX thread starts/stops the per-mode monitor
 * decoders on the transition. */
static _Atomic bool   g_monitor_enabled    = false;
/* Receive diversity running: the extra receiver's decoders are up, and every
 * decoded frame goes through the duplicate filter (rx_diversity.h). */
static _Atomic bool   g_div_active         = false;
static _Atomic int32_t g_div_logged_delay = INT32_MIN;    /* last delay logged */
/* Frames the extra receiver decoded first: answered from it, or data only.
 * Counted, not logged one by one: with the extra receiver near 0 ms that is
 * about half of all frames (the lines are at DEBUG). */
static _Atomic uint32_t g_div_first_answered, g_div_first_data;

/* --- Spectrum data for UI waterfall display --- */
#include "freedv/modem_stats.h"
static float g_rx_spectrum_dB[MODEM_STATS_NSPEC];
static pthread_mutex_t g_spectrum_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_spectrum_sample_rate = 8000;
static bool g_spectrum_valid = false;
/* Bumped on every new FFT frame.  Readers compare it against what they last
 * saw, which lets several of them (the websocket publisher, an embedded UI,
 * both at once) each take every frame exactly once — a destructive read would
 * have them stealing frames from each other. */
static uint64_t g_spectrum_seq = 0;
static struct MODEM_STATS g_spectrum_stats;
static bool g_spectrum_stats_inited = false;

/* --- TX audio gain (linear multiplier applied to modulator samples) --- */
static _Atomic float g_tx_gain      = 1.0f;
static _Atomic float g_tx_peak_dbfs = -120.0f;

void modem_set_tx_gain(float linear)
{
    if (!isfinite(linear) || linear < 0.0f) linear = 1.0f;
    if (linear > 100.0f) linear = 100.0f;   /* +40 dB safety cap */
    atomic_store(&g_tx_gain, linear);
}

float modem_get_tx_gain(void)
{
    return atomic_load(&g_tx_gain);
}

/* Host DRIVELEVEL: attenuation, MODEM_DRIVE_MIN_DB..0 dB, on everything the
 * modem keys -- data frames below the operator's TX gain, the tuning carrier
 * below the level TUNE set -- so a host can lower the drive but never raise
 * it past what the operator set.  Not saved: each start is at 0 dB. */
static _Atomic int   g_drive_milli  = 0;      /* dB * 1000 */
static _Atomic float g_drive_linear = 1.0f;

int modem_set_drive_db(float db)
{
    if (!isfinite(db) || db < MODEM_DRIVE_MIN_DB || db > 0.0f)
        return -1;
    atomic_store(&g_drive_milli, (int)lrintf(db * 1000.0f));
    atomic_store(&g_drive_linear, powf(10.0f, db / 20.0f));
    return 0;
}

static float tx_gain_now(void)
{
    return atomic_load(&g_tx_gain) * atomic_load(&g_drive_linear);
}

/* --- TX keying delay (ms), waited after PTT ON before audio is handed to
 * the playback device. Covers the local radio relay's switch time and,
 * beyond that, gives a slow external PTT (host app driving a serial/CAT
 * relay off the "PTT ON" TNC notification) time to actually key the radio
 * before the signal starts. Default 10ms is the relay-switch baseline. */
static _Atomic int g_tx_delay_ms = 10;

void modem_set_tx_delay_ms(int delay_ms)
{
    if (delay_ms < 0)    delay_ms = 0;
    if (delay_ms > 2000) delay_ms = 2000;
    atomic_store(&g_tx_delay_ms, delay_ms);
}

int modem_get_tx_delay_ms(void)
{
    return atomic_load(&g_tx_delay_ms);
}

/* Automatic notch for steady carriers on the captured audio
 * (modem/rx_notch.c, docs/RX-NOTCH-FINDINGS.md): off by default.  Read once,
 * when the receive thread starts; MERCURY_NOTCH overrides the ini value when
 * set ("1" switches it on, any other value off). */
static _Atomic bool g_rx_notch = false;

void modem_set_rx_notch(bool on)
{
    atomic_store(&g_rx_notch, on);
}

/* Receive diversity (#532): the extra receiver's settings, set once before
 * the RX thread starts (it reads them when it starts). */
static bool          g_div_enabled = false;
static rx_extra_cfg_t g_div_input;
static char          g_div_bind[64];
static uint32_t      g_div_delay_ms = 300;

void modem_set_diversity(bool enabled, const char *udp_bind, int udp_port,
                         int sample_rate, int channels, int delay_ms)
{
    g_div_enabled = enabled;
    snprintf(g_div_bind, sizeof(g_div_bind), "%s", udp_bind ? udp_bind : "");
    g_div_input.bind_addr = g_div_bind;
    g_div_input.port = udp_port;
    g_div_input.rate = sample_rate;
    g_div_input.channels = channels;
    g_div_delay_ms = delay_ms > 0 ? (uint32_t)delay_ms : 0;
}

static char g_div_rtp_group[128], g_div_rtp_iface[32];

void modem_set_diversity_rtp(bool rtp, const char *group, const char *iface, int port,
                             uint32_t ssrc)
{
    snprintf(g_div_rtp_group, sizeof(g_div_rtp_group), "%s", group ? group : "");
    snprintf(g_div_rtp_iface, sizeof(g_div_rtp_iface), "%s", iface ? iface : "");
    g_div_input.rtp = rtp;
    g_div_input.rtp_group = g_div_rtp_group;
    g_div_input.rtp_iface = g_div_rtp_iface;
    g_div_input.rtp_port = port;
    g_div_input.rtp_ssrc = ssrc;
}

static bool rx_notch_setting(void)
{
    const char *e = getenv("MERCURY_NOTCH");
    if (e && *e)
        return e[0] == '1';
    return atomic_load(&g_rx_notch);
}

/* Impulse noise blanker on the captured audio (modem/rx_blanker.c,
 * docs/RX-BLANKER-FINDINGS.md): off by default.  Read once, when the receive
 * thread starts; MERCURY_NB overrides the ini value when set ("1" on, any
 * other value off). */
static _Atomic bool g_rx_blanker = false;

void modem_set_rx_blanker(bool on)
{
    atomic_store(&g_rx_blanker, on);
}

static bool rx_blanker_setting(void)
{
    const char *e = getenv("MERCURY_NB");
    if (e && *e)
        return e[0] == '1';
    return atomic_load(&g_rx_blanker);
}

float modem_get_tx_peak_dbfs(void)
{
    return atomic_load(&g_tx_peak_dbfs);
}

/* --- ATU tuning carrier (host "TUNE" command) ------------------------
 *
 * A steady single tone with the transmitter keyed, so an antenna tuner can
 * find a match.  VARA HF drives its TUNE button the same way (~1 kHz), and
 * the host syntax mirrors VARA's: TUNE -<dB> / TUNE ? / TUNE OFF.
 *
 * SAFETY IS THE WHOLE DESIGN HERE.  Unlike every other transmission Mercury
 * makes, this one has no protocol underneath it: nothing bounds it except us.
 * A carrier left keyed cooks a finals stage and jams the channel, so:
 *   * a hard deadline (MODEM_TUNE_MAX_S) unkeys even if the host never sends
 *     TUNE OFF, dies, or drops the control socket;
 *   * the loop tops the playback ring up in short chunks and never blocks on
 *     a full ring, so a stalled audio consumer cannot pin PTT on;
 *   * send_modulated_data() refuses while tuning, and tuning refuses while a
 *     link is up or a burst is in flight — the two can never key together.
 *
 * The requested level is absolute dBFS at the sound card and deliberately
 * does NOT go through g_tx_gain: "TUNE -15" must mean -15 dBFS, not -15 dBFS
 * times whatever the modulator gain happens to be.
 */
#define MODEM_TUNE_TONE_HZ       1000.0   /* VARA-compatible tuning tone      */
#define MODEM_TUNE_MAX_S         60       /* hard unkey deadline (seconds)    */
#define MODEM_TUNE_MIN_DBFS      (-60.0f)
#define MODEM_TUNE_MAX_DBFS      (0.0f)   /* above 0 dBFS would just clip     */
#define MODEM_TUNE_CHUNK_SAMPLES 800      /* 100 ms @ 8 kHz                   */
/* Keep at most this much audio queued, so TUNE OFF and the deadline both take
 * effect within ~one chunk instead of after the whole ring drains. */
#define MODEM_TUNE_RING_HIGH_BYTES (4800 * (int)sizeof(int32_t))   /* 600 ms */

static void modem_cut_tx(const char *why);   /* a session's end stops its keydown (key_and_play) */

static _Atomic bool     g_tune_active      = false;
static _Atomic bool     g_tune_stop        = false;
static _Atomic int      g_tune_dbfs_milli  = -15000;  /* dBFS * 1000 */
static _Atomic uint64_t g_tune_deadline_ms = 0;
static pthread_t        g_tune_tid;
static pthread_mutex_t  g_tune_lock = PTHREAD_MUTEX_INITIALIZER;
static bool             g_tune_running = false;   /* guarded by g_tune_lock */
/* Set by tune_thread, under g_tune_lock, once the safety limit has ended the
 * tone: from then on the thread only drains and unkeys, and a TUNE must start
 * a new one rather than retune this one. */
static _Atomic bool     g_tune_expired = false;

bool modem_tune_active(void)
{
    return atomic_load(&g_tune_active);
}

float modem_tune_level_dbfs(void)
{
    return (float)atomic_load(&g_tune_dbfs_milli) / 1000.0f;
}

/* The level the carrier is generated at: what TUNE set, lowered by the
 * host's DRIVELEVEL.  tune_thread reads it for every chunk, so a carrier
 * already on follows a change within ~100 ms. */
static float modem_tune_effective_dbfs(void)
{
    float eff = (float)(atomic_load(&g_tune_dbfs_milli) + atomic_load(&g_drive_milli)) / 1000.0f;
    return eff < MODEM_TUNE_MIN_DBFS ? MODEM_TUNE_MIN_DBFS : eff;
}

static void *tune_thread(void *unused)
{
    (void)unused;
    static const double TWO_PI = 6.283185307179586476925286766559;
    const double dphi = TWO_PI * MODEM_TUNE_TONE_HZ / (double)FREEDV_FS_8000;
    int32_t chunk[MODEM_TUNE_CHUNK_SAMPLES];
    double phase = 0.0;
    bool timed_out = false;

    ptt_on();

    while (!mercury_stop && !atomic_load(&g_tune_stop))
    {
        if (time_now_ms() >= atomic_load(&g_tune_deadline_ms))
        {
            /* Decide under the lock, so a TUNE that is moving the deadline
             * either lands before this check (and the tone goes on) or sees
             * g_tune_expired and starts a new tone.  Only try it: TUNE OFF
             * joins this thread while holding the lock, and it sets
             * g_tune_stop first, which ends the loop without the lock. */
            if (pthread_mutex_trylock(&g_tune_lock) != 0)
            {
                usleep(1000);
                continue;
            }
            timed_out = time_now_ms() >= atomic_load(&g_tune_deadline_ms);
            if (timed_out)
                atomic_store(&g_tune_expired, true);
            pthread_mutex_unlock(&g_tune_lock);
            if (timed_out)
                break;
        }

        /* Never block on a full ring while keyed — poll instead, so the
         * deadline above is always reachable. */
        if ((int)size_buffer(playback_buffer) >= MODEM_TUNE_RING_HIGH_BYTES)
        {
            usleep(10000);
            continue;
        }

        float dbfs = modem_tune_effective_dbfs();
        double amp = pow(10.0, (double)dbfs / 20.0) * 2147483648.0;
        for (int i = 0; i < MODEM_TUNE_CHUNK_SAMPLES; i++)
        {
            double v = sin(phase) * amp;
            phase += dphi;
            if (phase >= TWO_PI) phase -= TWO_PI;
            if (v >=  2147483647.0)      chunk[i] = INT32_MAX;
            else if (v <= -2147483648.0) chunk[i] = INT32_MIN;
            else                         chunk[i] = (int32_t)v;
        }
        write_buffer(playback_buffer, (uint8_t *)chunk, sizeof(chunk));
        atomic_store(&g_tx_peak_dbfs, dbfs);
    }

    /* Let what is already queued play out before unkeying, but bound the
     * wait: a wedged consumer must not hold the transmitter up. */
    uint64_t tail_deadline = time_now_ms() + 2000;
    while (!mercury_stop && size_buffer(playback_buffer) > 0 &&
           time_now_ms() < tail_deadline)
        usleep(1000);
    usleep(TAIL_TIME_US);

    ptt_off();
    atomic_store(&g_tune_active, false);

    if (timed_out)
        HLOGW("tune", "tuning carrier stopped: %d s safety limit reached",
              MODEM_TUNE_MAX_S);
    else
        HLOGI("tune", "tuning carrier stopped");
    return NULL;
}

int modem_tune_start(float dbfs)
{
    if (!isfinite(dbfs) || dbfs < MODEM_TUNE_MIN_DBFS || dbfs > MODEM_TUNE_MAX_DBFS)
    {
        HLOGW("tune", "refused: level %.1f dBFS outside [%.0f, %.0f]",
              (double)dbfs, (double)MODEM_TUNE_MIN_DBFS, (double)MODEM_TUNE_MAX_DBFS);
        return -1;
    }

    pthread_mutex_lock(&g_tune_lock);

    /* The safety limit ended the last tone: collect its thread (it may still
     * be playing out its tail and unkeying, so this waits for that), then
     * start afresh below.  Left running, the TUNE would answer OK and set a
     * level that nothing transmits, and skip the check for a burst in flight. */
    if (g_tune_running && atomic_load(&g_tune_expired))
    {
        pthread_join(g_tune_tid, NULL);
        g_tune_running = false;
    }

    /* A tuning carrier on top of a live link would key over the session and
     * trash it; an in-flight burst already owns the transmitter.  The tone
     * itself keys PTT (ptt_on() sets the trx state to TX), so while tuning
     * that TX is ours: let a re-issued TUNE through to retune the level
     * below instead of refusing it as "transmit in progress". */
    if (arq_is_link_connected() || (!g_tune_running && arq_get_trx() == TX))
    {
        pthread_mutex_unlock(&g_tune_lock);
        HLOGW("tune", "refused: link connected or transmit in progress");
        return -2;
    }

    atomic_store(&g_tune_dbfs_milli, (int)lrintf(dbfs * 1000.0f));
    atomic_store(&g_tune_deadline_ms, time_now_ms() + MODEM_TUNE_MAX_S * 1000ULL);

    if (g_tune_running)
    {
        /* Re-issuing TUNE while tuning retunes the level and restarts the
         * safety timer — what an operator adjusting drive expects. */
        pthread_mutex_unlock(&g_tune_lock);
        HLOGI("tune", "tuning carrier level set to %.1f dBFS", (double)dbfs);
        return 0;
    }

    atomic_store(&g_tune_stop, false);
    atomic_store(&g_tune_expired, false);
    atomic_store(&g_tune_active, true);
    if (pthread_create(&g_tune_tid, NULL, tune_thread, NULL) != 0)
    {
        atomic_store(&g_tune_active, false);
        pthread_mutex_unlock(&g_tune_lock);
        HLOGE("tune", "could not start tuning thread");
        return -3;
    }
    g_tune_running = true;
    pthread_mutex_unlock(&g_tune_lock);

    HLOGI("tune", "tuning carrier ON: %.0f Hz at %.1f dBFS, max %d s",
          MODEM_TUNE_TONE_HZ, (double)dbfs, MODEM_TUNE_MAX_S);
    return 0;
}

void modem_tune_stop(void)
{
    pthread_mutex_lock(&g_tune_lock);
    if (g_tune_running)
    {
        atomic_store(&g_tune_stop, true);
        pthread_join(g_tune_tid, NULL);
        g_tune_running = false;
    }
    pthread_mutex_unlock(&g_tune_lock);
}

/* Convert a 16-bit modulator sample to a 32-bit playback sample with gain
 * and saturation: int16 into the upper bits of int32, raised by TX_BASE_GAIN,
 * via a multiply, not a left shift: shifting a negative int32 is undefined
 * in C.  Saturates
 * against INT32 limits using a >= / <= compare because the literal
 * 2147483647.0f rounds up to 2^31 in float, so a strict > would let the
 * boundary case fall through to an undefined int cast.  *peak_fs, if
 * non-NULL, is raised to the pre-saturation magnitude |fs| so the UI meter
 * reflects the true post-gain level (it can read above full-scale, i.e. the
 * amount of clipping) rather than the clamped sample. */
/* The modulators leave half the int16 range unused: the OFDM modes clip
 * their peaks at 16384 (-6 dBFS) and MFSK peaks at -6.5 dBFS.  On a radio
 * whose power setting is reached only by a full-scale signal (the sBitx
 * through radiod) that cost a quarter of the power.  4 dB more puts the
 * peaks at about -2 dBFS: a resampler on the way (radiod's upsampler) was
 * seen to add 1 dB to an MFSK peak.  tx_gain_db trims around this level;
 * TUNE does not go through it. */
#define TX_BASE_GAIN 1.5849f   /* +4 dB */

static inline int32_t tx_sample_with_gain(int16_t sample, float gain, float *peak_fs)
{
    float fs = (float)sample * (65536.0f * TX_BASE_GAIN) * gain;
    if (peak_fs)
    {
        float mag = fabsf(fs);
        if (mag > *peak_fs) *peak_fs = mag;
    }
    if (fs >=  2147483647.0f) return INT32_MAX;
    if (fs <= -2147483648.0f) return INT32_MIN;
    return (int32_t)fs;
}

#define ARQ_ACTION_WAIT_MS 100
#define RX_TX_DRAIN_SAMPLES 160
#define RX_DECODE_CHUNK_SAMPLES 160
#define RX_IDLE_SLEEP_US 5000
/* Floor for the RX capture backlog cap and the per-plane decoder rings: 2 s of
 * 8 kHz audio.  Both are raised at runtime to hold the ladder's longest burst
 * (see rx_burst_capacity_samples) -- 2 s alone is SHORTER THAN A SINGLE FRAME
 * of every payload mode we ship (DATAC15 4.4 s, DATAC4 5.8 s, DATAC17 7.4 s),
 * so a decoder that fell even slightly behind had its burst truncated and
 * could never resync on it.  Only DATAC16 control frames (3.74 s) came close
 * to fitting, which is why an affected link shows healthy control traffic and
 * a dead payload plane.
 *
 * The cap still exists for the reason it was added (issue #81: unbounded
 * decode latency on cores slower than real time) -- it is now just set to the
 * smallest value that cannot destroy a burst that is still arriving. */
#define RX_BACKLOG_FLOOR_SAMPLES 16000
/* Margin over the longest burst: covers the inter-burst guard plus scheduling
 * jitter, so a burst that arrives while the worker is briefly descheduled is
 * still held whole. */
#define RX_BURST_GUARD_S 3.0f

/* Samples the RX side must be able to hold: the ladder's longest burst plus
 * guard, never less than the 2 s floor. */
static int rx_burst_capacity_samples(void)
{
    int need = (int)((arq_protocol_longest_burst_s() + RX_BURST_GUARD_S) * 8000.0f);
    return (need > RX_BACKLOG_FLOOR_SAMPLES) ? need : RX_BACKLOG_FLOOR_SAMPLES;
}

/* Persistent per-mode codec pool.  One backend instance per mode, opened once
 * at init and kept alive; the active TX modem and each RX decoder point at a
 * pooled instance.  A generic slot array replaces the former hand-enumerated
 * freedv-only struct, so any backend (freedv, mfsk, ...) can register a mode. */
typedef struct {
    int           mode;
    modem_codec_t codec;   /* {backend, ctx} */
    size_t        payload; /* bytes_per_modem_frame - 2 (CRC16) */
} modem_pool_slot_t;

/* MODEM_POOL_MAX is defined next to modem_inst_lock[], which must have one
 * entry per slot. */
static modem_pool_slot_t modem_mode_pool[MODEM_POOL_MAX];
static int               modem_mode_pool_n = 0;

/* Spectrum/waterfall FFT gate: set false when no UI consumes it. */
static atomic_bool g_spectrum_enabled = true;

void modem_set_spectrum_enabled(bool enabled)
{
    atomic_store_explicit(&g_spectrum_enabled, enabled, memory_order_relaxed);
}

/* ---- TX waterfall -------------------------------------------------------
 * A radio shows your own signal while you transmit.  Mercury froze the display
 * on key-up, because the spectrum slot was fed only from the capture path.
 * Feed it from the transmitted burst too.
 *
 * Same slot, same lock, same sequence counter as RX, so the publisher thread
 * and the wire format need no change at all.  Only one writer is ever active:
 * the link is half duplex, so RX decode and TX modulation do not overlap.  The
 * FFT runs inline under the lock exactly as the RX path does.
 *
 * Samples are at modem rate -- what g_spectrum_sample_rate already reports --
 * so the frequency axis matches RX and the display does not jump on key-up.
 *
 * Gated by g_spectrum_enabled, the same switch the RX FFT above uses: one
 * waterfall control for both directions, so turning it off in the UI stops the
 * work rather than computing frames nobody consumes.  Unlike RX, there is no
 * channel-busy consumer to keep it alive -- occupancy is meaningless while we
 * are the ones occupying the channel. */

/* Publish one slice of a burst, `pos` samples in.  Called repeatedly while the
 * burst drains, so the waterfall scrolls in step with the audio actually going
 * out instead of painting a single line per burst. */
static void publish_tx_spectrum_at(const int32_t *buf, size_t total,
                                   size_t pos, int sample_rate)
{
    if (!atomic_load_explicit(&g_spectrum_enabled, memory_order_relaxed)
        || buf == NULL || pos >= total)
        return;

    size_t n = total - pos;
    if (n > MODEM_STATS_NSPEC)
        n = MODEM_STATS_NSPEC;

    static COMP tx_fdm[MODEM_STATS_NSPEC];
    for (size_t i = 0; i < n; i++) {
        /* tx_sample_with_gain() emits int32 full scale; the spectrum code wants
         * raw i16 amplitude and normalises that itself. */
        tx_fdm[i].real = (float)(buf[pos + i] >> 16);
        tx_fdm[i].imag = 0.0f;
    }

    pthread_mutex_lock(&g_spectrum_lock);
    /* The stats struct is opened lazily, and TX gets there first: mercury sends
     * CALL before it has decoded anything, so without this the very first burst
     * of a connect runs the FFT over an unopened MODEM_STATS. */
    if (!g_spectrum_stats_inited)
    {
        modem_stats_open(&g_spectrum_stats);
        g_spectrum_stats_inited = true;
    }
    modem_stats_get_rx_spectrum(&g_spectrum_stats, g_rx_spectrum_dB, tx_fdm, (int)n);
    g_spectrum_sample_rate = sample_rate;
    g_spectrum_seq++;
    pthread_mutex_unlock(&g_spectrum_lock);
}

/* One line per publisher tick; faster is wasted, the UI runs at 20 fps. */
#define TX_SPECTRUM_STEP_MS 50

/* --- Channel-busy (occupancy) detector --------------------------------------
 * VARA-style "channel busy" detection off the RX spectrum FFT.  Opt-in
 * (disabled by default); when enabled the RX worker classifies occupancy and
 * emits VARA-compatible "BUSY ON"/"BUSY OFF" to the host on each transition.
 * g_channel_busy is the latched debounced state for the TX-initiation gate. */
static atomic_bool  g_busy_enabled = false;
static atomic_bool  g_channel_busy = false;
static busy_cfg_t   g_busy_cfg     = { .threshold_db = 10.0f, .hysteresis_db = 3.0f,
                                       .on_debounce_ms = 300, .hang_ms = 1500 };
static pthread_mutex_t g_busy_cfg_lock = PTHREAD_MUTEX_INITIALIZER;
/* Owned solely by the RX worker thread — no lock needed. */
static busy_state_t g_busy_state   = { .busy = false, .noise_floor_db = 0.0f,
                                       .inited = false, .above_since_ms = 0,
                                       .below_since_ms = 0 };
/* Set by modem_busy_channel_changed (control thread), taken by the RX worker. */
static atomic_bool  g_busy_reseed_req = false;
/* busy_reseed_on_hop / BUSYRESEED: off by default (docs/TNC.md, "Scanning
 * hosts", for the trade-off). */
static atomic_bool  g_busy_reseed_on_hop = false;

void modem_busy_channel_changed(void)
{
    atomic_store_explicit(&g_busy_reseed_req, true, memory_order_relaxed);
}

void modem_set_busy_reseed_on_hop(bool enabled)
{
    atomic_store_explicit(&g_busy_reseed_on_hop, enabled, memory_order_relaxed);
}

bool modem_get_busy_reseed_on_hop(void)
{
    return atomic_load_explicit(&g_busy_reseed_on_hop, memory_order_relaxed);
}

/* Callable while running (BUSYDETECT).  The RX worker sees the change on its
 * next chunk: switched off, it sends BUSY OFF if the host was told BUSY ON;
 * switched on, it waits BUSY_HOP_HOLDOFF_MS, then takes a fresh noise floor. */
void modem_set_busy_detect_enabled(bool enabled)
{
    atomic_store_explicit(&g_busy_enabled, enabled, memory_order_relaxed);
    if (!enabled)
        atomic_store_explicit(&g_channel_busy, false, memory_order_relaxed);
}

bool modem_get_busy_detect_enabled(void)
{
    return atomic_load_explicit(&g_busy_enabled, memory_order_relaxed);
}

void modem_set_busy_cfg(float threshold_db, float hysteresis_db,
                        uint32_t on_debounce_ms, uint32_t hang_ms)
{
    pthread_mutex_lock(&g_busy_cfg_lock);
    g_busy_cfg.threshold_db   = threshold_db;
    g_busy_cfg.hysteresis_db  = hysteresis_db;
    g_busy_cfg.on_debounce_ms = on_debounce_ms;
    g_busy_cfg.hang_ms        = hang_ms;
    pthread_mutex_unlock(&g_busy_cfg_lock);
}

/* One busy setting while running.  The RX worker copies g_busy_cfg at each
 * classification, so a new value applies from the next one: no restart, and
 * no new noise floor. */
#define BUSY_CFG_FIELD(type, field, set, get)              \
    void set(type v)                                       \
    {                                                      \
        pthread_mutex_lock(&g_busy_cfg_lock);              \
        g_busy_cfg.field = v;                              \
        pthread_mutex_unlock(&g_busy_cfg_lock);            \
    }                                                      \
    type get(void)                                         \
    {                                                      \
        pthread_mutex_lock(&g_busy_cfg_lock);              \
        type v = g_busy_cfg.field;                         \
        pthread_mutex_unlock(&g_busy_cfg_lock);            \
        return v;                                          \
    }
BUSY_CFG_FIELD(float,    threshold_db,  modem_set_busy_threshold_db,  modem_get_busy_threshold_db)
BUSY_CFG_FIELD(float,    hysteresis_db, modem_set_busy_hysteresis_db, modem_get_busy_hysteresis_db)
BUSY_CFG_FIELD(uint32_t, on_debounce_ms, modem_set_busy_on_debounce_ms, modem_get_busy_on_debounce_ms)
BUSY_CFG_FIELD(uint32_t, hang_ms,       modem_set_busy_hang_ms,       modem_get_busy_hang_ms)
#undef BUSY_CFG_FIELD

bool modem_channel_busy(void)
{
    return atomic_load_explicit(&g_channel_busy, memory_order_relaxed);
}

static uint64_t monotonic_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ((uint64_t)ts.tv_sec * 1000ULL) + ((uint64_t)ts.tv_nsec / 1000000ULL);
}

/* --- Carrier offset of the last frame decoded (the UI's freq_offset) ---
 * What the far radio's dial is off by, as we hear it, which an operator
 * otherwise has no way to see -- nor a station's broken sample clock, which
 * shows as an offset too (1.5 % of 1500 Hz is 23 Hz).  Set by every decoder
 * but the monitors, which hear other stations' traffic. */
static _Atomic float    g_rx_foff_hz = 0.0f;
static _Atomic uint64_t g_rx_foff_ms = 0;      /* when; 0 = never */

/* Caller holds the codec instance's lock. */
static void note_rx_freq_offset(const modem_codec_t *codec)
{
    float hz;
    if (!codec->be->get_freq_offset || !codec->be->get_freq_offset(codec->ctx, &hz))
        return;
    uint64_t now = monotonic_ms();
    atomic_store(&g_rx_foff_hz, hz);
    atomic_store(&g_rx_foff_ms, now ? now : 1);
}

/* Carousel session seed (see arq_modem_set_crc_seed_fn).  While set, HARQ is
 * off: consecutive carousel frames are different codewords, never copies. */
static _Atomic bool g_crc_seed_active = false;
/* The seed itself, and a count of every change: the extra receiver's
 * decoders are not in the pool modem_apply_crc_seed walks, so each applies
 * the seed to its own instances when it sees the count move. */
static _Atomic uint32_t g_crc_seed_value = 0;
static _Atomic uint32_t g_crc_seed_gen = 0;

/* The peer's offset, for the pattern detectors (mfsk_pattern_set_rx_offset):
 * from its own MFSK frames only, those that carry the session's seed -- not a
 * CALL from another station, nor an OFDM frame, which decodes only within the
 * patterns' own search anyway.  The MFSK decoders search +/-94 Hz at every
 * geometry; the pattern detector, centred, about 90 at the floor's and 45 at
 * the 500 Hz floor's (BW500): a link between the two moved data and lost
 * every ACK and BREAK (N3JXB and KG9NI, 2026-11-23: ~100 Hz apart, 0 of 13
 * patterns heard).  The offset is in Hz whichever MFSK measured it.  Cleared when a session's seed is set or dropped
 * (modem_apply_crc_seed).  Caller holds the codec instance's lock. */
static void note_peer_pattern_offset(const modem_codec_t *codec, int mode, bool seeded)
{
    float hz;
    if (!seeded || !atomic_load(&g_crc_seed_active) || !mercury_mode_is_mfsk(mode) ||
        !codec->be->get_freq_offset || !codec->be->get_freq_offset(codec->ctx, &hz))
        return;
    float was = mfsk_pattern_rx_offset();
    mfsk_pattern_set_rx_offset(hz);
    if (fabsf(hz - was) >= 15.0f)
        HLOGI("modem-rx", "the peer's MFSK arrives %+.0f Hz off: its patterns are looked for there", (double)hz);
}

bool modem_get_rx_freq_offset(float *hz, uint64_t *age_ms)
{
    uint64_t at = atomic_load(&g_rx_foff_ms);
    if (!at)
        return false;
    uint64_t now = monotonic_ms();
    if (hz)     *hz = atomic_load(&g_rx_foff_hz);
    if (age_ms) *age_ms = now > at ? now - at : 0;
    return true;
}

static bool arq_mode_policy_ready_snapshot(bool have_snapshot, const arq_runtime_snapshot_t *snapshot)
{
    return have_snapshot && snapshot && snapshot->initialized;
}

static bool is_supported_split_mode(int mode)
{
    return mode == FREEDV_MODE_DATAC1 ||
           mode == FREEDV_MODE_DATAC3 ||
           mode == FREEDV_MODE_DATAC4 ||
           mode == FREEDV_MODE_DATAC13 ||
           mode == FREEDV_MODE_DATAC15 ||
           mode == FREEDV_MODE_DATAC16 ||
           mode == FREEDV_MODE_DATAC17 ||
           mode == FREEDV_MODE_QAM16C2 ||
           mode == FREEDV_MODE_DATAC17W ||
           mode == FREEDV_MODE_QAM16C2W ||
           mode == FREEDV_MODE_DATAN1 ||
           mode == FREEDV_MODE_QAM16N1 ||
           mode == FREEDV_MODE_QAM16N2 ||
           mode == FREEDV_MODE_QAM64C2 ||
           mode == FREEDV_MODE_QAM64C2W ||
           mode == MERCURY_MODE_MFSK ||
           mode == MERCURY_MODE_MFSK_N32 ||
           mode == MERCURY_MODE_MFSK_W2 ||
           mercury_mode_is_mfsk_sc(mode) ||
           mode == MERCURY_MODE_PSK3;
}

static bool is_payload_split_mode(int mode)
{
    return mode == FREEDV_MODE_DATAC1 ||
           mode == FREEDV_MODE_DATAC3 ||
           mode == FREEDV_MODE_DATAC4 ||
           mode == FREEDV_MODE_DATAC15 ||
           mode == FREEDV_MODE_DATAC17 ||
           mode == FREEDV_MODE_QAM16C2 ||
           mode == FREEDV_MODE_DATAC17W ||
           mode == FREEDV_MODE_QAM16C2W ||
           mode == FREEDV_MODE_DATAN1 ||
           mode == FREEDV_MODE_QAM16N1 ||
           mode == FREEDV_MODE_QAM16N2 ||
           mode == FREEDV_MODE_QAM64C2 ||
           mode == FREEDV_MODE_QAM64C2W ||
           mode == MERCURY_MODE_MFSK ||
           mode == MERCURY_MODE_MFSK_N32 ||
           mode == MERCURY_MODE_MFSK_W2 ||
           mercury_mode_is_mfsk_sc(mode) ||
           mode == MERCURY_MODE_PSK3;
}

bool modem_listen_mode_switchable(int mode) { return is_payload_split_mode(mode); }

/* Which backend owns a given mode. Every current mode is FreeDV; the MFSK
 * fringe mode registers its own backend here (Stage 2). */
static const modem_backend_t *backend_for_mode(int mode)
{
    if (mercury_mode_is_mfsk(mode))
        return &modem_backend_mfsk;
    if (mercury_mode_is_psk(mode))
        return &modem_backend_psk;
    /* The control mode's decoder hears the short control frame too. */
    if (mode == FREEDV_MODE_DATAC16)
        return &modem_backend_ctl;
    return &modem_backend_freedv;
}

static void clear_mode_pool_locked(void)
{
    for (int i = 0; i < modem_mode_pool_n; i++)
    {
        modem_pool_slot_t *s = &modem_mode_pool[i];
        if (s->codec.be && s->codec.ctx)
            s->codec.be->close(s->codec.ctx);
    }
    memset(modem_mode_pool, 0, sizeof(modem_mode_pool));
    modem_mode_pool_n = 0;
}

static int pool_open_mode_locked(int mode, int frames_per_burst, int verbosity)
{
    if (modem_mode_pool_n >= MODEM_POOL_MAX)
        return -1;
    const modem_backend_t *be = backend_for_mode(mode);
    void *ctx = be->open(mode);
    if (!ctx)
        return -1;
    if (be->configure)
        be->configure(ctx, frames_per_burst, verbosity);
    modem_pool_slot_t *s = &modem_mode_pool[modem_mode_pool_n++];
    s->mode = mode;
    s->codec.be = be;
    s->codec.ctx = ctx;
    s->payload = (size_t)(be->bits_per_frame(ctx) / 8) - 2;
    return 0;
}

/* What the pool was opened with: the extra receiver's own instances are
 * configured the same way, so they decode exactly what the pool's do. */
static int g_pool_frames_per_burst = 1;
static int g_pool_verbosity = 0;

static int init_mode_pool_locked(int frames_per_burst, int freedv_verbosity)
{
    static const int pool_modes[] = {
        FREEDV_MODE_DATAC16, FREEDV_MODE_DATAC15, FREEDV_MODE_DATAC13,
        FREEDV_MODE_DATAC4,  FREEDV_MODE_DATAC3,  FREEDV_MODE_DATAC1,
        FREEDV_MODE_DATAC17, FREEDV_MODE_QAM16C2, MERCURY_MODE_MFSK,
        MERCURY_MODE_MFSK_N32,
        /* the BW2750 and BW500 rungs (car_session_level_mode) */
        FREEDV_MODE_DATAC17W, FREEDV_MODE_QAM16C2W, FREEDV_MODE_DATAN1,
        FREEDV_MODE_QAM16N1, FREEDV_MODE_QAM16N2,
        FREEDV_MODE_QAM64C2, FREEDV_MODE_QAM64C2W,   /* rung 7 */
        MERCURY_MODE_MFSK_W2,          /* BW2300/BW2750 rung 1 */
        MERCURY_MODE_PSK3,             /* BW2300/BW2750 rung 2 */
        MERCURY_MODE_MFSK_SC, MERCURY_MODE_MFSK_N32_SC,   /* the short connect frames */
        MERCURY_MODE_PSKC,             /* the short control frame (transmit; the control
                                        * mode's decoder hears it) */
    };
    _Static_assert(sizeof(pool_modes) / sizeof(pool_modes[0]) <= MODEM_POOL_MAX,
                   "pool_modes[] has more modes than MODEM_POOL_MAX slots");
    clear_mode_pool_locked();
    for (size_t i = 0; i < sizeof(pool_modes) / sizeof(pool_modes[0]); i++)
    {
        if (pool_open_mode_locked(pool_modes[i], frames_per_burst, freedv_verbosity) < 0)
        {
            clear_mode_pool_locked();
            return -1;
        }
    }
    return 0;
}

/* Fill ctx (MODEM_POOL_MAX entries) by iterating the pool: the counts belong
 * to the pool, not to a counter.  Caller holds modem_pool_lock. */
static int pool_acq_fold_contexts_locked(void **ctx)
{
    int n = 0;

    for (int i = 0; i < modem_mode_pool_n; i++)
    {
        const modem_pool_slot_t *s = &modem_mode_pool[i];
        if (s->codec.be == &modem_backend_freedv)
            ctx[n++] = s->codec.ctx;
        else if (s->codec.be == &modem_backend_ctl)
            ctx[n++] = modem_ctl_freedv_ctx(s->codec.ctx);
    }
    return n;
}

/* Which per-instance lock guards this codec context.  Pool slots are filled
 * once in init_modem and never move, so this needs no lock of its own: the
 * pointers it compares against are stable for the life of the process. */
/* Instances outside the pool that one RX worker owns -- the MFSK call
 * listeners' and the monitor decoders' -- each get a lock of their own here.
 * They used to share modem_inst_lock_other, which a decoder holds across the
 * demodulation, so all of them ran one at a time: with MONITOR ON that was
 * ten monitor decoders and the call listener on one core, which fell behind
 * real time on a Pi Zero 2W, the call listener's ring among those that
 * overflowed, while the other three cores idled (#753).
 *
 * Registered before the owning worker starts and released after it is
 * joined, so a lookup never races its own entry's registration. */
#define MODEM_OWN_INST_MAX 32
static _Atomic(void *)  modem_own_inst_ctx[MODEM_OWN_INST_MAX];
static pthread_mutex_t  modem_own_inst_lock[MODEM_OWN_INST_MAX];
static pthread_once_t   modem_own_inst_once = PTHREAD_ONCE_INIT;

static void modem_own_inst_init(void)
{
    for (int i = 0; i < MODEM_OWN_INST_MAX; i++)
        pthread_mutex_init(&modem_own_inst_lock[i], NULL);
}

/* Give a worker-owned instance its own lock.  With the table full it keeps
 * the shared one: correct, just not parallel. */
static void modem_own_inst_register(void *ctx)
{
    if (!ctx)
        return;
    pthread_once(&modem_own_inst_once, modem_own_inst_init);
    for (int i = 0; i < MODEM_OWN_INST_MAX; i++)
    {
        void *expected = NULL;
        if (atomic_compare_exchange_strong(&modem_own_inst_ctx[i], &expected, ctx))
            return;
    }
    HLOGW("modem", "no private lock left for a decoder instance: it shares one");
}

static void modem_own_inst_release(void *ctx)
{
    if (!ctx)
        return;
    for (int i = 0; i < MODEM_OWN_INST_MAX; i++)
    {
        void *expected = ctx;
        if (atomic_compare_exchange_strong(&modem_own_inst_ctx[i], &expected, NULL))
            return;
    }
}

static pthread_mutex_t *modem_inst_lock_for(void *ctx)
{
    if (!ctx) return &modem_inst_lock_other;
    for (int i = 0; i < modem_mode_pool_n; i++)
        if (modem_mode_pool[i].codec.ctx == ctx) return &modem_inst_lock[i];
    for (int i = 0; i < MODEM_OWN_INST_MAX; i++)
        if (atomic_load(&modem_own_inst_ctx[i]) == ctx) return &modem_own_inst_lock[i];
    return &modem_inst_lock_other;
}

/* Return the pooled codec instance for a mode (be==NULL if not pooled). */
static modem_codec_t pooled_codec_for_mode_locked(int mode, size_t *payload_bytes)
{
    for (int i = 0; i < modem_mode_pool_n; i++)
    {
        if (modem_mode_pool[i].mode == mode)
        {
            if (payload_bytes) *payload_bytes = modem_mode_pool[i].payload;
            return modem_mode_pool[i].codec;
        }
    }
    if (payload_bytes) *payload_bytes = 0;
    return (modem_codec_t){0};
}

static bool is_pooled_codec_locked(const modem_codec_t *c)
{
    if (!c || !c->ctx)
        return false;
    for (int i = 0; i < modem_mode_pool_n; i++)
        if (modem_mode_pool[i].codec.ctx == c->ctx)
            return true;
    return false;
}

static uint32_t compute_bitrate_bps_locked(const modem_codec_t *c)
{
    uint32_t bits_per_modem_frame = (uint32_t)c->be->bits_per_frame(c->ctx);
    uint32_t tx_modem_samples = (uint32_t)c->be->n_tx_samples(c->ctx);
    uint32_t modem_sample_rate = (uint32_t)c->be->sample_rate(c->ctx);

    if (tx_modem_samples == 0)
        return 0;

    return (uint32_t)(((uint64_t)bits_per_modem_frame * modem_sample_rate + (tx_modem_samples / 2)) / tx_modem_samples);
}

static uint32_t bitrate_level_from_payload_mode(int mode)
{
    switch (mode)
    {
    case FREEDV_MODE_DATAC1:
        return 1;
    case FREEDV_MODE_DATAC3:
        return 3;
    case FREEDV_MODE_DATAC4:
        return 4;
    case FREEDV_MODE_DATAC15:
        return 15;
    case FREEDV_MODE_DATAC17:
        return 17;
    case FREEDV_MODE_QAM16C2:
        return 25;
    case FREEDV_MODE_DATAC17W:
        return 26;
    case FREEDV_MODE_QAM16C2W:
        return 27;
    case FREEDV_MODE_DATAN1:
        return 28;
    case FREEDV_MODE_QAM16N1:
        return 29;
    case FREEDV_MODE_QAM16N2:
        return 30;
    case FREEDV_MODE_QAM64C2:
        return 31;
    case FREEDV_MODE_QAM64C2W:
        return 32;
    case MERCURY_MODE_MFSK:
    case MERCURY_MODE_MFSK_SC:
        return 100;
    case MERCURY_MODE_MFSK_N32:
    case MERCURY_MODE_MFSK_N32_SC:
        return 103;
    case MERCURY_MODE_MFSK_W2:
        return 104;
    case MERCURY_MODE_PSK3:
        return 110;
    default:
        return 15;
    }
}

/* Report a frame that is actually on the air -- one just decoded, or a burst
 * about to be sent -- as the link bitrate: BITRATE on the TNC port, and the
 * GUI's Bitrate field, which shows the last value sent.
 *
 * Only payload frames count.  DATAC16 carries the connect handshake, ACKs and
 * the other control frames at 42 bps whatever the link is doing.  The value
 * used to be the rate of the mode we were set to RECEIVE, refreshed on every
 * decoded frame including those ACKs, so a station sending DATAC17 while
 * receiving DATAC15 showed 68 bps throughout (AA5RL, 1.9.14 on 20 m).
 *
 * Caller holds the codec instance's lock. */
static void publish_link_bitrate(const modem_codec_t *codec, int mode)
{
    if (!modem_codec_valid(codec) || mode == FREEDV_MODE_DATAC16)
        return;
    tnc_send_bitrate(bitrate_level_from_payload_mode(mode),
                     compute_bitrate_bps_locked(codec));
}

/* MERCURY_RX_DUMP=<file>: every chunk the decoders are handed, raw s16le at
 * 8 kHz, so a frame missed on the air can be decoded offline.  TX periods are
 * not in it (the RX loop skips them); a log line once a second ties the sample
 * count to the log's clock.  Off unless the variable is set. */
static void rx_dump_chunk(const int16_t *s, int n)
{
    static FILE *f;
    static bool tried;
    static uint64_t total, next_mark;
    if (!tried)
    {
        tried = true;
        const char *path = getenv("MERCURY_RX_DUMP");
        if (path && *path)
        {
            f = fopen(path, "wb");
            if (f)
                HLOGI("modem-rx", "RX dump to %s (s16le, 8 kHz)", path);
            else
                HLOGW("modem-rx", "MERCURY_RX_DUMP: cannot open %s", path);
        }
    }
    if (!f)
        return;
    if (total >= next_mark)
    {
        HLOGI("modem-rx", "rx-dump sample=%llu", (unsigned long long)total);
        fflush(f);
        next_mark = total + 8000;
    }
    fwrite(s, sizeof(int16_t), (size_t)n, f);
    total += (uint64_t)n;
}

static int select_payload_rx_mode(const arq_runtime_snapshot_t *snapshot, bool ready)
{
    int mode = FREEDV_MODE_DATAC15;

    if (!ready || !snapshot)
        return mode;

    if (is_payload_split_mode(snapshot->preferred_rx_mode))
        mode = snapshot->preferred_rx_mode;
    else if (is_payload_split_mode(snapshot->peer_tx_mode))
        mode = snapshot->peer_tx_mode;  /* peer's TX mode = what our decoder must match */

    return mode;
}

/* Set the idle ("listen") payload mode: which payload mode this station sits
 * on when no ARQ session is up, and hence which broadcast frames it can hear
 * and send.  Pure state -- it deliberately does NOT switch the modem itself.
 * The TX thread's pure-broadcast branch and the RX payload worker (via ARQ's
 * peer_tx_mode -> select_payload_rx_mode) already converge on this every
 * iteration, exactly as they do for the ARQ ladder, so a forced switch here
 * would only race them.
 *
 * Returns 0 on success, MODEM_LISTEN_MODE_BAD for a mode that cannot be a
 * runtime payload mode or whose pool slot is not up yet, and
 * MODEM_LISTEN_MODE_BUSY if an ARQ session is up (the ladder owns the mode
 * then).  Nothing is changed unless the whole change is accepted. */
int modem_set_listen_mode(int mode)
{
    /* Runtime switching is limited to the pooled payload modes: DATAC16 is the
     * control mode, and DATAC0/DATAC13/DATAC14/FSK_LDPC have no pool slot to
     * switch to even though -m can start on some of them. */
    if (!is_payload_split_mode(mode))
        return MODEM_LISTEN_MODE_BAD;

    size_t frame_size = 0;
    pthread_mutex_lock(&modem_pool_lock);
    modem_codec_t codec = pooled_codec_for_mode_locked(mode, &frame_size);
    pthread_mutex_unlock(&modem_pool_lock);
    if (!codec.be || frame_size == 0)
        return MODEM_LISTEN_MODE_BAD;   /* pool not initialised yet */

    /* A host carousel sends at the listen mode's frame size: not under it. */
    if (bcast_carousel_sending())
        return MODEM_LISTEN_MODE_BUSY;

    /* Ask ARQ first: it is the one party that can refuse, and it owns the
     * idle-state test.  Doing this before touching the frame size keeps the
     * refusal clean -- a rejected command leaves every field untouched. */
    if (arq_set_listen_mode(mode) != 0)
        return MODEM_LISTEN_MODE_BUSY;

    atomic_store(&broadcast_frame_size, frame_size);
    atomic_store(&modem_listen_mode, mode);
    /* Broadcast TCP clients frame to this size; they re-read it per frame. */
    interfaces_set_broadcast_frame_size(frame_size);

    HLOGI("modem", "Listen mode set to %d (%s), broadcast frame size %zu",
          mode, mode_name_from_enum(mode), frame_size);
    return 0;
}

int modem_get_listen_mode(void)
{
    return atomic_load(&modem_listen_mode);
}

size_t modem_get_broadcast_frame_size(void)
{
    return atomic_load(&broadcast_frame_size);
}

/* --- Station messages (the beacon) ----------------------------------------
 * Each goes on a mode of its own, not the listen mode, so it cannot share the
 * broadcast ring, whose frames are all the listen mode's size.  Written by the
 * host's or the broadcast client's thread, taken by the TX thread. */
typedef struct {
    int     mode;
    size_t  len;                    /* the mode's whole frame, zero-padded */
    uint8_t frame[MAX_PAYLOAD];
} beacon_t;

static pthread_mutex_t beacon_lock = PTHREAD_MUTEX_INITIALIZER;
static beacon_t        beacon_q[MODEM_BEACON_QUEUE];
static int             beacon_head = 0, beacon_n = 0;

bool modem_beacon_mode_ok(int mode)
{
    return mode == FREEDV_MODE_DATAC16 || is_payload_split_mode(mode);
}

int modem_beacon_send(const uint8_t *frame, size_t len, int mode)
{
    if (!frame || len == 0 ||
        frame_header_packet_type(frame[0]) != PACKET_TYPE_STATION ||
        !modem_beacon_mode_ok(mode))
        return MODEM_BEACON_BAD;

    size_t frame_size = 0;
    pthread_mutex_lock(&modem_pool_lock);
    modem_codec_t codec = pooled_codec_for_mode_locked(mode, &frame_size);
    pthread_mutex_unlock(&modem_pool_lock);
    if (!codec.be || frame_size == 0 || len > frame_size || frame_size > MAX_PAYLOAD)
        return MODEM_BEACON_BAD;

    pthread_mutex_lock(&beacon_lock);
    if (beacon_n == MODEM_BEACON_QUEUE)
    {
        pthread_mutex_unlock(&beacon_lock);
        return MODEM_BEACON_FULL;
    }
    beacon_t *b = &beacon_q[(beacon_head + beacon_n) % MODEM_BEACON_QUEUE];
    b->mode = mode;
    b->len = frame_size;
    memcpy(b->frame, frame, len);
    memset(b->frame + len, 0, frame_size - len);
    beacon_n++;
    pthread_mutex_unlock(&beacon_lock);
    HLOGI("modem", "Station message queued for %s (%zu of %zu bytes)",
          mode_name_from_enum(mode), len, frame_size);
    return 0;
}

/* The mode the next one goes on, -1 with none waiting. */
static int beacon_next_mode(void)
{
    pthread_mutex_lock(&beacon_lock);
    int mode = beacon_n > 0 ? beacon_q[beacon_head].mode : -1;
    pthread_mutex_unlock(&beacon_lock);
    return mode;
}

/* The next one is Mercury's own gateway beacon (layout 2), not a host's. */
static bool beacon_next_is_gateway(void)
{
    pthread_mutex_lock(&beacon_lock);
    bool gw = beacon_n > 0 &&
              frame_header_extension(beacon_q[beacon_head].frame[0]) == GW_BEACON_LAYOUT;
    pthread_mutex_unlock(&beacon_lock);
    return gw;
}

static bool beacon_take(beacon_t *out)
{
    pthread_mutex_lock(&beacon_lock);
    bool have = beacon_n > 0;
    if (have)
    {
        *out = beacon_q[beacon_head];
        beacon_head = (beacon_head + 1) % MODEM_BEACON_QUEUE;
        beacon_n--;
    }
    pthread_mutex_unlock(&beacon_lock);
    return have;
}

/* --- Gateway beacon ([beacon], discussion #553) ---------------------------
 * When it is due and Mercury listens for calls with nothing else under way,
 * queue one layout-2 station message on DATAC16; the station-message path
 * below then sends it when the channel is clear, as it does a host's. */
static void gw_beacon_tick(const arq_runtime_snapshot_t *snap, bool arq_tx_queued)
{
    static bool warned_call = false;

    if (!gw_beacon_enabled())
        return;
    uint64_t now = virtual_clock_enabled() ? time_now_ms() : monotonic_ms();
    /* An unattended beacon never keys over a heard channel: a Mercury frame
     * being decoded, or, with [channel] busy_detect on, any signal.  It is
     * tried again 30-90 s later (gw_beacon_due). */
    bool idle = snap && snap->listening_for_calls && !arq_tx_queued &&
                !arq_session_active() && !bcast_carousel_sending() &&
                beacon_next_mode() < 0 && !arq_channel_heard();
    if (!gw_beacon_due(now, idle))
        return;

    gw_beacon_t b;
    memset(&b, 0, sizeof(b));
    char call[CALLSIGN_MAX_SIZE];
    arq_conn_get_calls(call, NULL, NULL, sizeof(call));
    size_t call_len = strlen(call);
    if (call_len == 0 || call_len >= sizeof(b.call))
    {
        if (!warned_call)
            HLOGW("modem", "Gateway beacon not sent: callsign '%s' does not fit it "
                           "(1 to %d characters, A-Z 0-9 - / .)",
                  call, GW_BEACON_CALL_MAX);
        warned_call = true;
        return;
    }
    memcpy(b.call, call, call_len + 1);

    uint32_t frequency_hz = 0;
    gw_beacon_get_config(NULL, b.grid, &frequency_hz, NULL);
    b.service = gw_beacon_next_service();   /* one a beacon, in turn */
    if (frequency_hz == 0)
    {
        /* No [beacon] frequency_hz: the radio's dial, if Mercury reads it
         * (CAT through Hamlib, or a radio it tunes itself) and the reading
         * is recent.  Otherwise the beacon says the frequency is unknown. */
        uint64_t hz = 0, age_ms = 0;
        if (radio_io_get_frequency(true, &hz, &age_ms) && hz > 0 &&
            hz <= UINT32_MAX && age_ms < 300000)
            frequency_hz = (uint32_t)hz;
    }
    b.frequency_hz = frequency_hz;
    b.bw_hz = arq_get_bw();

    uint8_t frame[GW_BEACON_LEN];
    if (gw_beacon_build(frame, &b) < 0)
    {
        if (!warned_call)
            HLOGW("modem", "Gateway beacon not sent: callsign '%s' does not fit it "
                           "(1 to %d characters, A-Z 0-9 - / .)",
                  call, GW_BEACON_CALL_MAX);
        warned_call = true;
        return;
    }
    warned_call = false;

    char desc[96];
    gw_beacon_format(&b, desc, sizeof(desc));
    int rc = modem_beacon_send(frame, sizeof(frame), FREEDV_MODE_DATAC16);
    if (rc == 0)
    {
        gw_beacon_service_sent(b.service);  /* not queued: it keeps its turn */
        HLOGI("modem", "Gateway beacon queued: %s", desc);
    }
    else
        HLOGW("modem", "Gateway beacon not queued (%d): %s", rc, desc);
}

void modem_set_monitor_enabled(bool enabled)
{
    atomic_store(&g_monitor_enabled, enabled);
}

bool modem_get_monitor_enabled(void)
{
    return atomic_load(&g_monitor_enabled);
}

static int maybe_switch_modem_mode(generic_modem_t *g_modem,
                                   int target_mode,
                                   int arq_trx,
                                   bool force_now)
{
    /* PSKC has a TX codec in the pool, but no separate split RX worker:
     * DATAC16's decoder hears it. Both carry 14 bytes, so silently keeping
     * DATAC16 here would also pass read_action_frames' size check. */
    if (!is_supported_split_mode(target_mode) && target_mode != MERCURY_MODE_PSKC)
        return 0;
    if (arq_trx == TX && !force_now)
        return 0;

    pthread_mutex_lock(&modem_pool_lock);
    int current_mode = g_modem->mode;
    if (current_mode == target_mode)
    {
        pthread_mutex_unlock(&modem_pool_lock);
        return 0;
    }
    /* Debounce in signal time under a virtual clock: the anti-thrash intent
     * is relative to the audio timeline, and at a fast lockstep pace (10-60x
     * wall) a 250 ms WALL debounce blocks mode switches for many virtual
     * seconds -- long enough to starve the control<->payload ladder and stall
     * the data phase. time_now_ms() == monotonic wall when virtual is off. */
    uint64_t now_ms = virtual_clock_enabled() ? time_now_ms() : monotonic_ms();
    if (!force_now &&
        modem_last_switch_ms != 0 &&
        (now_ms - modem_last_switch_ms) < 250)
    {
        pthread_mutex_unlock(&modem_pool_lock);
        return 0;
    }
    size_t payload_bytes_per_modem_frame = 0;
    modem_codec_t new_codec = pooled_codec_for_mode_locked(target_mode, &payload_bytes_per_modem_frame);
    if (!modem_codec_valid(&new_codec))
    {
        pthread_mutex_unlock(&modem_pool_lock);
        return -1;
    }
    g_modem->codec = new_codec;
    g_modem->mode = target_mode;
    g_modem->payload_bytes_per_modem_frame = payload_bytes_per_modem_frame;
    modem_freedv_epoch++;
    modem_last_switch_ms = now_ms;
    pthread_mutex_unlock(&modem_pool_lock);
    arq_set_active_modem_mode(target_mode, payload_bytes_per_modem_frame);

    HLOGD("modem", "Switched modem mode to %d (%s), payload=%zu",
          target_mode, mode_name_from_enum(target_mode), payload_bytes_per_modem_frame);
    return 1;
}

int init_modem(generic_modem_t *g_modem, int mode, int frames_per_burst, int test_mode, int freedv_verbosity)
{
// connect to shared memory buffers (skip if audioio already set them up)
    bool shm_connected = false;
    if (capture_buffer == NULL)
    {
try_shm_connect1:
        capture_buffer = circular_buf_connect_shm(SIGNAL_BUFFER_SIZE, SIGNAL_INPUT);
        if (capture_buffer == NULL)
        {
            HLOGI("modem", "Shared memory not created. Waiting for the radio daemon");
            sleep(1);
            goto try_shm_connect1;
        }
        shm_connected = true;
    }

    if (playback_buffer == NULL)
    {
try_shm_connect2:
        playback_buffer = circular_buf_connect_shm(SIGNAL_BUFFER_SIZE, SIGNAL_OUTPUT);
        if (playback_buffer == NULL)
        {
            HLOGI("modem", "Shared memory not created. Waiting for the radio daemon...");
            sleep(1);
            goto try_shm_connect2;
        }
    }

    if (shm_connected)
        HLOGI("modem", "Connected to Shared Memory Radio I/O tx/rx buffers.");
    modem_owns_radio_buffers = shm_connected;

    // buffers for the ARQ datalink
    uint8_t *buffer_tx = (uint8_t *) malloc(DATA_TX_BUFFER_SIZE);
    uint8_t *buffer_tx_control = (uint8_t *) malloc(DATA_TX_BUFFER_SIZE);
    uint8_t *buffer_rx = (uint8_t *) malloc(DATA_RX_BUFFER_SIZE);
    data_tx_buffer_arq = circular_buf_init(buffer_tx, DATA_TX_BUFFER_SIZE);
    data_tx_buffer_arq_control = circular_buf_init(buffer_tx_control, DATA_TX_BUFFER_SIZE);
    data_rx_buffer_arq = circular_buf_init(buffer_rx, DATA_RX_BUFFER_SIZE);

    // buffers for the broadcast datalink
    buffer_tx = (uint8_t *) malloc(DATA_TX_BUFFER_SIZE);
    buffer_rx = (uint8_t *) malloc(DATA_RX_BUFFER_SIZE);
    data_tx_buffer_broadcast = circular_buf_init(buffer_tx, DATA_TX_BUFFER_SIZE);
    data_rx_buffer_broadcast = circular_buf_init(buffer_rx, DATA_RX_BUFFER_SIZE);
    
    HLOGI("modem", "Created data buffers for ARQ and BROADCAST datalink, tx/rx paths.");

    g_pool_frames_per_burst = frames_per_burst;
    g_pool_verbosity = freedv_verbosity;
    pthread_mutex_lock(&modem_pool_lock);
    if (init_mode_pool_locked(frames_per_burst, freedv_verbosity) < 0)
    {
        pthread_mutex_unlock(&modem_pool_lock);
        HLOGE("modem", "Failed to initialize persistent FreeDV pool");
        return -1;
    }
    if (modem_freedv_acq_fold_setting())
    {
        void *contexts[MODEM_POOL_MAX];
        char line[256];
        int n = pool_acq_fold_contexts_locked(contexts);
        int declined = modem_freedv_acq_fold_log_line(contexts, n, line, sizeof(line));
        if (declined > 0)
            HLOGW("modem", "%s", line);
        else
            HLOGI("modem", "%s", line);
    }

    size_t payload_bytes_per_modem_frame = 0;
    g_modem->codec = pooled_codec_for_mode_locked(mode, &payload_bytes_per_modem_frame);
    if (!modem_codec_valid(&g_modem->codec))
    {
        /* Not in the pool: open a standalone instance for this startup mode. */
        const modem_backend_t *be = backend_for_mode(mode);
        void *ctx = be->open(mode);
        if (!ctx)
        {
            pthread_mutex_unlock(&modem_pool_lock);
            HLOGE("modem", "Failed to open modem mode %d", mode);
            return -1;
        }
        if (be->configure)
            be->configure(ctx, frames_per_burst, freedv_verbosity);
        g_modem->codec.be = be;
        g_modem->codec.ctx = ctx;
        payload_bytes_per_modem_frame = (size_t)(be->bits_per_frame(ctx) / 8) - 2;
    }
    pthread_mutex_unlock(&modem_pool_lock);

    g_modem->mode = mode;
    g_modem->payload_bytes_per_modem_frame = payload_bytes_per_modem_frame;
    atomic_store(&broadcast_frame_size, payload_bytes_per_modem_frame);
    /* Seed the listen mode from -m, whatever it is.  Runtime changes are
     * restricted to pooled payload modes (see modem_set_listen_mode), but the
     * startup mode may legitimately be one that is not runtime-switchable
     * (DATAC0/DATAC14/FSK_LDPC), so do not filter it here -- that would change
     * startup behaviour for those modes. */
    atomic_store(&modem_listen_mode, mode);
    /* Let the ARQ FSM ask whether the channel is occupied, so a deferred
     * transmission does not key over one no decoder has synced on. */
    arq_modem_set_channel_busy_fn(modem_channel_busy);
    arq_modem_set_crc_seed_fn(modem_apply_crc_seed);
    /* A session's patterns go at its floor's geometry. */
    arq_modem_set_floor_mode_fn(mfsk_pattern_set_geometry);
    /* ABORT stops the keydown on the air. */
    arq_modem_set_cut_tx_fn(modem_cut_tx);
    
    int modem_sample_rate = g_modem->codec.be->sample_rate(g_modem->codec.ctx);
    {
        /* Each mode by name (the Go harness looks for them), from the pool. */
        char names[256] = "";
        for (int i = 0; i < modem_mode_pool_n; i++)
            snprintf(names + strlen(names), sizeof(names) - strlen(names), "%s%s",
                     i ? "/" : "", mode_name_from_enum(modem_mode_pool[i].mode));
        HLOGI("modem", "Initialized persistent mode pool (%d modes: %s), frames per burst: %d",
              modem_mode_pool_n, names, frames_per_burst);
    }
    /* Every LDPC instance decodes with the flat-array decoder and its SIMD
     * kernels; say which one the modem pool picked. */
    {
        const char *kernel = NULL;
        int instances = 0;

        for (int i = 0; i < modem_mode_pool_n; i++)
        {
            modem_codec_t *codec = &modem_mode_pool[i].codec;
            const char *candidate = NULL;

            if (codec->be == &modem_backend_freedv)
                candidate = modem_freedv_ldpc_kernel(codec->ctx);
            else if (codec->be == &modem_backend_ctl)
                candidate = modem_freedv_ldpc_kernel(modem_ctl_freedv_ctx(codec->ctx));
            else
                continue;
            if (candidate == NULL)
                continue;
            instances++;
            if (kernel == NULL)
                kernel = candidate;
        }

        if (kernel != NULL)
            HLOGI("modem", "LDPC decoder: %s (%d instances)", kernel, instances);
    }
    HLOGI("modem", "Active FreeDV mode at startup: %d (%s), verbosity: %d", mode, mode_name_from_enum(mode), freedv_verbosity);
    HLOGI("modem", "Modem expects sample rate: %d Hz", modem_sample_rate);
    HLOGI("modem", "Modem payload bytes per frame: %zu", payload_bytes_per_modem_frame);
    HLOGI("modem", "Split control/data mode switching: ENABLED");

    if (modem_sample_rate != 8000)
    {
        HLOGW("modem", "Modem sample rate is %d Hz, but audio I/O is configured for 8kHz!", modem_sample_rate);
        HLOGW("modem", "You need to adjust the resampling in audioio.c or use a different mode.");
    }

    // test if testing is enable
    if(test_mode == 1) // tx
    {
        run_tests_tx(g_modem);
    }
    if(test_mode == 2) // rx
    {
        run_tests_rx(g_modem);
    }

    // Create TX and RX threads.  Explicit 8 MB stacks: the codec2 OFDM
    // mod/demod paths allocate large VLA buffers for the wide modes (e.g.
    // DATAC16's LDPC interleaver), which overflows the macOS default pthread
    // stack of 512 KB (SIGBUS in ofdm_ldpc_interleave_tx); glibc's default is
    // 8 MB, so match it everywhere.
    {
        pthread_attr_t modem_thread_attr;
        pthread_attr_init(&modem_thread_attr);
        pthread_attr_setstacksize(&modem_thread_attr, 8 * 1024 * 1024);
        pthread_create(&tx_thread_tid, &modem_thread_attr, tx_thread, (void *)g_modem);
        pthread_create(&rx_thread_tid, &modem_thread_attr, rx_thread, (void *)g_modem);
        pthread_attr_destroy(&modem_thread_attr);
    }

    return 0;
}

static void drain_capture_buffer_fast(size_t samples)
{
    static int32_t *discard = NULL;
    static size_t discard_cap = 0;

    if (samples == 0)
        return;

    if (discard_cap < samples)
    {
        int32_t *new_discard = (int32_t *)realloc(discard, samples * sizeof(int32_t));
        if (!new_discard)
            return;
        discard = new_discard;
        discard_cap = samples;
    }

    read_buffer(capture_buffer, (uint8_t *)discard, samples * sizeof(int32_t));
}

int run_tests_tx(generic_modem_t *g_modem)
{
    size_t bytes_per_modem_frame = (size_t)(g_modem->codec.be->bits_per_frame(g_modem->codec.ctx) / 8);
    size_t payload_size = bytes_per_modem_frame - 2;  /* 2 bytes reserved for CRC by send_modulated_data */
    uint8_t *buffer = (uint8_t *)malloc(payload_size);

    if (!buffer)
    {
        printf("ERROR: Failed to allocate TX test buffer\n");
        return -1;
    }

    printf("TX test: bytes_per_modem_frame=%zu, payload_size=%zu\n",
           bytes_per_modem_frame, payload_size);

    int counter = 0;

    /* Stop on SIGINT/SIGTERM.  This used to be while(1): a signal only set
     * mercury_stop, the frame in flight finished and unkeyed, and the next one
     * keyed straight back up -- so `timeout 15 mercury -t` never stopped
     * transmitting, and only a second signal ended it, through _exit() with no
     * cleanup, possibly mid-frame with PTT still on.  Every frame unkeys at its
     * end (send_modulated_data), so leaving here leaves the radio unkeyed. */
    while (!mercury_stop)
    {
        /* Bytes that look random, as real traffic does (the carousel fills a
         * frame's spare room the same way).  A frame of zeros puts one symbol
         * on every carrier: it clips into peaks and reads several dB off on
         * the SNR estimate, so the maps fitted from these frames
         * (utils/snr_calib_sweep.sh) would not hold for real data. */
        uint32_t x = 0x6D2B79F5u * (uint32_t)(counter + 1);
        for (size_t i = 0; i < payload_size; i++)
        {
            x ^= x << 13; x ^= x >> 17; x ^= x << 5;
            buffer[i] = (uint8_t)(x >> 24);
        }
        buffer[0] = (uint8_t)(counter >> 8);
        if (payload_size > 1)
            buffer[1] = (uint8_t)counter;
        counter++;

        send_modulated_data(g_modem, buffer, 1);

        // lets not forget to discard the input buffer... as we are just transmitting
        size_t rx_discard = size_buffer(capture_buffer);
        if (rx_discard > 0)
        {
            clear_buffer(capture_buffer);
        }
    }

    free(buffer);
    return 0;
}


int run_tests_rx(generic_modem_t *g_modem)
{
    size_t bytes_per_modem_frame = (size_t)(g_modem->codec.be->bits_per_frame(g_modem->codec.ctx) / 8);
    size_t payload_size = bytes_per_modem_frame - 2;  /* RX returns frame with CRC, payload is 2 bytes less */
    uint8_t *buffer = (uint8_t *)malloc(bytes_per_modem_frame);

    if (!buffer)
    {
        printf("ERROR: Failed to allocate RX test buffer\n");
        return -1;
    }

    printf("RX test: bytes_per_modem_frame=%zu, payload_size=%zu\n",
           bytes_per_modem_frame, payload_size);

    size_t bytes_out = 0;
    int counter = 0;

    while(!mercury_stop)
    {
        receive_modulated_data(g_modem, buffer, &bytes_out);
        if (bytes_out == 0)
        {
            usleep(RX_IDLE_SLEEP_US);
            continue;
        }

        counter++;
        /* bytes_out includes CRC, actual payload is bytes_out - 2 */
        size_t payload_len = (bytes_out >= 2) ? bytes_out - 2 : bytes_out;

        printf("Frame %d (%zu payload bytes):\n", counter, payload_len);
        for (size_t j = 0; j < payload_len; j++)
        {
            printf("%02x ", buffer[j]);
            if ((j + 1) % 16 == 0) printf("\n");
        }
        printf("\n");
        /* Each frame as it decodes: redirected to a file, stdout is fully
         * buffered, and a killed test used to lose every frame it had. */
        fflush(stdout);
        usleep(RX_IDLE_SLEEP_US);
    }

    free(buffer);
    return 0;
}

int shutdown_modem(generic_modem_t *g_modem)
{
    /* Unkey and join the tuning thread first: it owns PTT and writes into the
     * playback ring, so tearing the rings down under it would both leave the
     * transmitter keyed and use freed memory. */
    modem_tune_stop();

    /* rx_thread reads the capture ring with a BLOCKING read_buffer() sized to
     * the decoder chunk.  By the time we get here the audio capture thread
     * has already exited, so if rx_thread parked on an empty ring after its
     * last mercury_stop check, nothing will ever wake it and the join below
     * hangs (normal builds usually win this race; sanitizer-instrumented
     * builds lose it deterministically).  Feed one chunk of silence larger
     * than any decoder chunk (max freedv nin is ~3.5k samples) so a parked
     * reader wakes, re-checks mercury_stop, and exits.  tx_thread is safe: it
     * size-checks every ring before its blocking reads. */
    if (capture_buffer)
    {
        static int32_t wake_silence[8192]; /* zero-filled, > max chunk */
        if (circular_buf_free_size(capture_buffer) >= sizeof(wake_silence))
            write_buffer(capture_buffer, (uint8_t *)wake_silence, sizeof(wake_silence));
    }

    // Wait for threads to finish
    pthread_join(tx_thread_tid, NULL);
    pthread_join(rx_thread_tid, NULL);
    
    if (modem_owns_radio_buffers)
    {
        if (capture_buffer) {
            circular_buf_disconnect_shm(capture_buffer, SIGNAL_BUFFER_SIZE);
            circular_buf_free_shm(capture_buffer);
            capture_buffer = NULL;
        }
        if (playback_buffer) {
            circular_buf_disconnect_shm(playback_buffer, SIGNAL_BUFFER_SIZE);
            circular_buf_free_shm(playback_buffer);
            playback_buffer = NULL;
        }
        modem_owns_radio_buffers = false;
    }

    free(data_tx_buffer_arq->buffer);
    free(data_tx_buffer_arq_control->buffer);
    free(data_rx_buffer_arq->buffer);
    free(data_tx_buffer_broadcast->buffer);
    free(data_rx_buffer_broadcast->buffer);
    circular_buf_free(data_tx_buffer_arq);
    circular_buf_free(data_tx_buffer_arq_control);
    circular_buf_free(data_rx_buffer_arq);
    circular_buf_free(data_tx_buffer_broadcast);
    circular_buf_free(data_rx_buffer_broadcast);
    
    pthread_mutex_lock(&modem_pool_lock);
    if (modem_codec_valid(&g_modem->codec) && !is_pooled_codec_locked(&g_modem->codec))
        g_modem->codec.be->close(g_modem->codec.ctx);
    g_modem->codec = (modem_codec_t){0};
    clear_mode_pool_locked();
    pthread_mutex_unlock(&modem_pool_lock);

    return 0;
}

/* Worst-case samples for one burst of `frames` frames on `codec`: preamble,
 * frames, postamble.  Conservative on the pre/postamble. */
static size_t burst_audio_max_samples(const modem_codec_t *codec, int frames)
{
    size_t n_mod_out = (size_t)codec->be->n_tx_samples(codec->ctx);
    return 2 * (2 * n_mod_out) + (size_t)frames * n_mod_out;
}

/* Samples the TX scratch buffer must hold for one builder call on `codec`:
 * a preamble or postamble can be longer than a frame (a burst codec's are),
 * so size it for the conservative pre/postamble estimate. */
static size_t burst_scratch_samples(const modem_codec_t *codec)
{
    return 2 * (size_t)codec->be->n_tx_samples(codec->ctx);
}

/* Append one burst -- preamble, `frames` frames with their CRC16, postamble --
 * modulated on `codec` to tx_buffer at *total.  Caller holds the instance
 * lock and has sized tx_buffer with burst_audio_max_samples(). */
static void append_burst_audio(const modem_codec_t *codec, const uint8_t *bytes_in, int frames,
                               uint16_t crc_seed, int32_t *tx_buffer, size_t *total,
                               int16_t *mod_out_short, float tx_gain, float *peak_fs)
{
    size_t bytes_per_modem_frame = (size_t)(codec->be->bits_per_frame(codec->ctx) / 8);
    size_t payload_bytes = bytes_per_modem_frame - 2;  /* 2 bytes reserved for CRC16 */
    uint8_t frame_with_crc[bytes_per_modem_frame];

    int n_preamble = codec->be->preamble_tx(codec->ctx, mod_out_short);
    for (int i = 0; i < n_preamble; i++)
        tx_buffer[(*total)++] = tx_sample_with_gain(mod_out_short[i], tx_gain, peak_fs);

    for (int i = 0; i < frames; i++)
    {
        memcpy(frame_with_crc, &bytes_in[payload_bytes * i], payload_bytes);
        /* Receive diversity: the extra receiver will hear this frame at full
         * strength; the filter must know it is ours (rx_diversity.h). */
        if (atomic_load(&g_div_active))
            rxdiv_note_tx(frame_with_crc, payload_bytes, monotonic_ms());
        uint16_t crc16 = freedv_gen_crc16(frame_with_crc, payload_bytes) ^ crc_seed;
        frame_with_crc[bytes_per_modem_frame - 2] = crc16 >> 8;
        frame_with_crc[bytes_per_modem_frame - 1] = crc16 & 0xff;

        int n = codec->be->rawdata_tx(codec->ctx, mod_out_short, frame_with_crc);
        for (int j = 0; j < n; j++)
            tx_buffer[(*total)++] = tx_sample_with_gain(mod_out_short[j], tx_gain, peak_fs);
    }

    int n_postamble = codec->be->postamble_tx(codec->ctx, mod_out_short);
    for (int i = 0; i < n_postamble; i++)
        tx_buffer[(*total)++] = tx_sample_with_gain(mod_out_short[i], tx_gain, peak_fs);
}

/* Key the transmitter, play `total_samples` of pre-built audio, unkey.  ARQ's
 * TX_STARTED reports the modem's current mode, so set that first. */
/* A carousel keydown belongs to the generation in which it was queued.
 * Sampling only after dequeue misses an ABORT while the worker is asleep
 * or preempted: the old keydown can then play its whole 27 s. */
/* Why the last cut was asked for: a string literal, for the log. */
static _Atomic(const char *) g_tx_cut_why = "session over";
static unsigned         g_tx_taken_gen = 0;
/* Only the TX worker's transmissions are cut: another caller of key_and_play
 * (run_tests_tx, -t) never takes an action, and its count would be stale. */
static pthread_t        g_tx_worker;
static _Atomic bool     g_tx_worker_known = false;

static void modem_cut_tx(const char *why)
{
    if (why)
        atomic_store(&g_tx_cut_why, why);
}

/* The TX worker, as it takes an action (or none) off the queue. */
static void tx_note_taken(const arq_action_t *action)
{
    if (!atomic_load(&g_tx_worker_known))
    {
        g_tx_worker = pthread_self();
        atomic_store(&g_tx_worker_known, true);
    }
    g_tx_taken_gen = action && action->type == ARQ_ACTION_TX_KEYDOWN
                   ? action->cut_gen : arq_modem_cut_generation();
}

static bool tx_cut_asked(void)
{
    return atomic_load(&g_tx_worker_known) && pthread_equal(pthread_self(), g_tx_worker) &&
           arq_modem_cut_generation() != g_tx_taken_gen;
}

/* The cut, if one was asked for: the audio not yet played is dropped, so the
 * radio carries the playback device's own buffer at most before PTT drops. */
static bool tx_cut_now(void)
{
    if (!tx_cut_asked())
        return false;
    clear_buffer(playback_buffer);
    return true;
}

static void key_and_play(int mode, size_t frame_size, int32_t *tx_buffer,
                         size_t total_samples, float peak_fs)
{
    /* A pattern has no coded frame. Keep its short ACK or BREAK intact,
     * as before; only a coded keydown participates in TX cancellation. */
    bool coded = frame_size != 0;
    /* Publish the post-gain, pre-saturation TX peak for the UI meter.
     * peak_fs was accumulated as |fs| inside tx_sample_with_gain before any
     * clamping, so it reflects the true level: at 0 dBFS the signal is right
     * at the clip ceiling, above 0 dBFS it is clipping by that many dB. */
    {
        float dbfs = -120.0f;
        if (peak_fs > 0.0f)
        {
            /* 0 dBFS reference is the symmetric full scale 2^31 (= |INT32_MIN|),
             * since peak_fs is a pre-saturation magnitude that ranges over
             * +/-2^31; the ~4e-9 dB gap to INT32_MAX is irrelevant here. */
            float lin = peak_fs / 2147483648.0f;
            dbfs = 20.0f * log10f(lin);
            if (dbfs < -120.0f) dbfs = -120.0f;
        }
        atomic_store(&g_tx_peak_dbfs, dbfs);
    }


    /* === STEP 2: Key transmitter and send pre-generated audio === */

    if (coded && tx_cut_asked())
    {
        /* Cut before it keyed: the carousel still waits for its end. */
        HLOGI("modem-tx", "keydown dropped before keying (ABORT)");
        arq_modem_ptt_off();
        return;
    }
    ptt_on();
    arq_modem_ptt_on(mode, frame_size);

    if (virtual_clock_enabled())
    {
        /* Virtual clock (-x sock): the lockstep transport drains playback at
         * the sim's pace and time_now_ms() advances with it, so PTT must span
         * the burst IN SIGNAL TIME.  The wall-clock sleeps of the else-branch
         * would tear the keyed window away from the audio actually on the
         * virtual cable (observed: back-to-back CALL bursts with ~4 ms listen
         * gaps -- the caller could never hear the ACCEPT).  Hold PTT until the
         * ring is fully handed to the transport AND virtual time has passed
         * the burst end plus the tail; the wall poll below only paces the
         * check, progress itself is virtual. */
        uint64_t t0_ms      = time_now_ms();
        uint64_t burst_ms   = ((uint64_t)total_samples * 1000ULL) / FREEDV_FS_8000;
        uint64_t tail_ms    = TAIL_TIME_US / 1000;

        write_buffer(playback_buffer, (uint8_t *)tx_buffer, total_samples * sizeof(int32_t));

        uint64_t next_spec_ms = t0_ms;
        while (!mercury_stop &&
               (size_buffer(playback_buffer) > 0 ||
                time_now_ms() < t0_ms + burst_ms + tail_ms))
        {
            if (coded && tx_cut_now())
            {
                HLOGI("modem-tx", "keydown cut short (%s)", atomic_load(&g_tx_cut_why));
                break;
            }
            uint64_t now = time_now_ms();
            if (now >= next_spec_ms)
            {
                /* Paced by elapsed playout, not by write progress: the ring is
                 * filled far faster than it drains. */
                size_t pos = (size_t)(((now - t0_ms) * FREEDV_FS_8000) / 1000ULL);
                publish_tx_spectrum_at(tx_buffer, total_samples, pos, FREEDV_FS_8000);
                next_spec_ms = now + TX_SPECTRUM_STEP_MS;
            }
            usleep(1000);
        }
    }
    else
    {
        /* Wait for radio relay to switch, plus any extra keying delay
         * configured for a slower external PTT path. */
        usleep((useconds_t)modem_get_tx_delay_ms() * 1000);

        /* Write entire pre-generated buffer to playback */
        write_buffer(playback_buffer, (uint8_t *)tx_buffer, total_samples * sizeof(int32_t));

        /* Wait for all samples to be played out, publishing the waterfall as we
         * go so the UI scrolls during the burst rather than after it.
         *
         * Sleep to an ABSOLUTE deadline, never `usleep(step)` in a loop.  usleep
         * may return late but never early, so relative steps accumulate their
         * overshoot: on a host with a coarse scheduler tick (Windows defaults to
         * ~15.6 ms) a 4.41 s burst paced in 50 ms steps holds PTT for ~5.5 s.
         * That 1.1 s of dead carrier lands exactly where the peer's ACK is —
         * the IRS answers 700 ms after decoding — so every ACK collided with our
         * own tail and the link stalled at ack_timeout/retry forever, while the
         * Linux station (7 ms of drift over the same burst) looked fine.
         * Re-deriving the sleep from elapsed time each pass keeps the total
         * bounded by one tick however coarse the tick is. */
        uint64_t playback_duration_us = ((uint64_t)total_samples * 1000000ULL) / FREEDV_FS_8000;
        uint64_t t_start_ms = hermes_uptime_ms();
        uint64_t waited_us = 0;
        /* ...but not past a shutdown.  The playback thread stops at the same
         * signal, so the rest of the frame never reaches the radio anyway, and
         * waiting it out kept PTT keyed over silence for up to the frame's
         * whole airtime (27 s for a two-frame MFSK keydown) -- past main()'s
         * 10 s alarm, which then killed the process with the key still down;
         * on a HERMES SHM station the radio daemon holds it there. */
        while (waited_us < playback_duration_us && !mercury_stop)
        {
            if (coded && tx_cut_now())
            {
                HLOGI("modem-tx", "keydown cut short (%s) %llu of %llu ms in",
                      atomic_load(&g_tx_cut_why),
                      (unsigned long long)(waited_us / 1000ULL),
                      (unsigned long long)(playback_duration_us / 1000ULL));
                break;
            }
            size_t pos = (size_t)((waited_us * FREEDV_FS_8000) / 1000000ULL);
            publish_tx_spectrum_at(tx_buffer, total_samples, pos, FREEDV_FS_8000);

            uint64_t elapsed_us = (hermes_uptime_ms() - t_start_ms) * 1000ULL;
            uint64_t sleep_us = tx_pace_sleep_us(waited_us, elapsed_us,
                                                 playback_duration_us,
                                                 (uint64_t)TX_SPECTRUM_STEP_MS * 1000ULL,
                                                 &waited_us);
            if (sleep_us)
                usleep((useconds_t)sleep_us);
        }

        /* Give some tail time before turning off PTT */
        usleep(TAIL_TIME_US);
    }

    ptt_off();
    arq_modem_ptt_off();
}

/* Samples of silence ahead of the first preamble: gives the radio RX->TX relay
 * and the peer's audio path time to settle before the preamble arrives. */
#define TX_HEAD_SILENCE_MS   100
/* Silence after the last postamble, before PTT drops. */
#define TX_TAIL_SILENCE_MS   200

int send_modulated_data(generic_modem_t *g_modem, uint8_t *bytes_in, int frames_per_burst)
{
    /* Which instance is active is pool state; USING it is instance state.
     * Take the pool lock only long enough to read the pointer, then hold that
     * instance's lock for the modulation itself.  Keeping the pool lock here
     * would block the decoders on OTHER modes for the whole TX build, which is
     * exactly the serialisation this split removes -- while dropping the
     * instance lock would let TX and a decoder on the SAME mode touch one
     * codec context concurrently, which is a real race. */
    pthread_mutex_lock(&modem_pool_lock);
    modem_codec_t codec = g_modem->codec;
    pthread_mutex_unlock(&modem_pool_lock);
    if (!modem_codec_valid(&codec))
        return -1;

    pthread_mutex_t *ilock = modem_inst_lock_for(codec.ctx);
    pthread_mutex_lock(ilock);
    int mode = codec.be->get_mode(codec.ctx);

    publish_link_bitrate(&codec, mode);

    /* Inter-burst silence */
    int samples_silence = FREEDV_FS_8000 * TX_TAIL_SILENCE_MS / 1000;
    if (mode == FREEDV_MODE_FSK_LDPC)
    {
        int fsk_settle_samples = codec.be->n_nom_samples(codec.ctx);
        if (fsk_settle_samples > samples_silence)
            samples_silence = fsk_settle_samples;
    }
    int samples_head = FREEDV_FS_8000 * TX_HEAD_SILENCE_MS / 1000;

    /* A receiver that misses the first DISCONNECT must be able to
     * acquire the second by its own preamble. Give it time to
     * reset after the first postamble, in the same PTT interval. */
    bool pair = frames_per_burst == 2 && mode == ARQ_CONTROL_MODE &&
                frame_header_packet_type(bytes_in[0]) == PACKET_TYPE_ARQ_CONTROL &&
                bytes_in[ARQ_HDR_SUBTYPE_IDX] == ARQ_SUBTYPE_DISCONNECT &&
                (bytes_in[ARQ_HDR_FLAGS_IDX] & ARQ_DISCONNECT_MORE);
    int gap = FREEDV_FS_8000 * ARQ_DISCONNECT_GAP_MS / 1000;
    size_t audio = pair ? 2 * burst_audio_max_samples(&codec, 1) + gap
                        : burst_audio_max_samples(&codec, frames_per_burst);
    size_t max_samples = (size_t)samples_head + audio + (size_t)samples_silence;
    int32_t *tx_buffer = (int32_t *)malloc(max_samples * sizeof(int32_t));
    int16_t *mod_out_short = (int16_t *)malloc(burst_scratch_samples(&codec) * sizeof(int16_t));
    if (!tx_buffer || !mod_out_short)
    {
        printf("ERROR: Failed to allocate TX buffer\n");
        free(tx_buffer);
        free(mod_out_short);
        pthread_mutex_unlock(ilock);
        return -1;
    }

    /* Never modulate on top of a tuning carrier: the tune thread owns PTT and
     * the playback ring until TUNE OFF or its safety deadline. */
    if (atomic_load(&g_tune_active))
    {
        HLOGW("modem", "TX suppressed: tuning carrier active (send TUNE OFF)");
        free(tx_buffer);
        free(mod_out_short);
        pthread_mutex_unlock(ilock);
        return -1;
    }

    size_t total_samples = 0;
    float tx_gain = tx_gain_now();
    float peak_fs = 0.0f;  /* pre-saturation peak magnitude across this burst */

    for (int i = 0; i < samples_head; i++)
        tx_buffer[total_samples++] = 0;
    if (pair)
    {
        append_burst_audio(&codec, bytes_in, 1, 0, tx_buffer, &total_samples,
                           mod_out_short, tx_gain, &peak_fs);
        for (int i = 0; i < gap; i++)
            tx_buffer[total_samples++] = 0;
        bytes_in += ARQ_CONTROL_FRAME_SIZE;
        frames_per_burst = 1;
    }
    append_burst_audio(&codec, bytes_in, frames_per_burst, 0, tx_buffer, &total_samples,
                       mod_out_short, tx_gain, &peak_fs);
    for (int i = 0; i < samples_silence; i++)
        tx_buffer[total_samples++] = 0;
    pthread_mutex_unlock(ilock);

    key_and_play(g_modem->mode, g_modem->payload_bytes_per_modem_frame + 2,
                 tx_buffer, total_samples, peak_fs);

    free(tx_buffer);
    free(mod_out_short);
    return 0;
}

/* A keydown of separate bursts (arq_keydown_t): each frame is its own burst on
 * its own pooled instance, with its silence before it; one TX_STARTED /
 * TX_COMPLETE pair for the whole keydown.  The frames of a carousel round
 * share one mode, and its receiver re-acquires on each preamble. */
static int send_modulated_keydown(generic_modem_t *g_modem, const arq_keydown_t *kd)
{
    if (!kd || kd->n < 1 || kd->n > ARQ_KEYDOWN_FRAMES)
        return -1;
    if (atomic_load(&g_tune_active))
    {
        HLOGW("modem", "TX suppressed: tuning carrier active (send TUNE OFF)");
        return -1;
    }

    modem_codec_t inst[ARQ_KEYDOWN_FRAMES];
    size_t max_samples = (size_t)FREEDV_FS_8000 * (TX_HEAD_SILENCE_MS + TX_TAIL_SILENCE_MS) / 1000;
    size_t nmo_max = 0;
    for (int i = 0; i < kd->n; i++)
    {
        size_t fb = 0;
        pthread_mutex_lock(&modem_pool_lock);
        inst[i] = pooled_codec_for_mode_locked(kd->f[i].mode, &fb);
        pthread_mutex_unlock(&modem_pool_lock);
        if (!modem_codec_valid(&inst[i]))
            return -1;
        pthread_mutex_t *l = modem_inst_lock_for(inst[i].ctx);
        pthread_mutex_lock(l);
        size_t payload = (size_t)inst[i].be->bits_per_frame(inst[i].ctx) / 8 - 2;
        size_t nmo = burst_scratch_samples(&inst[i]);
        max_samples += burst_audio_max_samples(&inst[i], 1);
        pthread_mutex_unlock(l);
        if (kd->f[i].len != payload)
        {
            HLOGW("modem-tx", "keydown frame %d: %zu bytes for mode %d (wants %zu)",
                  i, kd->f[i].len, kd->f[i].mode, payload);
            return -1;
        }
        if (nmo > nmo_max) nmo_max = nmo;
        if (i) max_samples += (size_t)FREEDV_FS_8000 * kd->f[i].gap_ms / 1000;
    }

    int32_t *tx_buffer = (int32_t *)malloc(max_samples * sizeof(int32_t));
    int16_t *mod_out_short = (int16_t *)malloc(nmo_max * sizeof(int16_t));
    if (!tx_buffer || !mod_out_short)
    {
        free(tx_buffer);
        free(mod_out_short);
        return -1;
    }

    /* The NAV header's slot: the header, then a gap, ahead of the first frame.
     * It is synthesised once the buffer is built, when the keydown's length --
     * which picks its class -- is known. */
    int n_nav = kd->nav ? mfsk_pattern_max_tx_samples() : 0;
    size_t nav_gap = kd->nav ? (size_t)FREEDV_FS_8000 * ARQ_NAV_GAP_MS / 1000 : 0;
    if (kd->nav)
    {
        int32_t *nb = (int32_t *)realloc(tx_buffer, (max_samples + (size_t)n_nav + nav_gap) * sizeof(int32_t));
        if (!nb)
        {
            free(tx_buffer);
            free(mod_out_short);
            return -1;
        }
        tx_buffer = nb;
    }

    size_t total = 0;
    float tx_gain = tx_gain_now();
    float peak_fs = 0.0f;
    for (int i = 0; i < FREEDV_FS_8000 * TX_HEAD_SILENCE_MS / 1000; i++)
        tx_buffer[total++] = 0;
    size_t nav_at = total;
    for (size_t i = 0; i < (size_t)n_nav + nav_gap; i++)
        tx_buffer[total++] = 0;
    for (int i = 0; i < kd->n; i++)
    {
        if (i)
            for (uint32_t s = 0; s < (uint32_t)FREEDV_FS_8000 * kd->f[i].gap_ms / 1000; s++)
                tx_buffer[total++] = 0;
        pthread_mutex_t *l = modem_inst_lock_for(inst[i].ctx);
        pthread_mutex_lock(l);
        publish_link_bitrate(&inst[i], kd->f[i].mode);
        append_burst_audio(&inst[i], kd->f[i].bytes, 1, kd->crc_seed, tx_buffer, &total,
                           mod_out_short, tx_gain, &peak_fs);
        pthread_mutex_unlock(l);
    }
    for (int i = 0; i < FREEDV_FS_8000 * TX_TAIL_SILENCE_MS / 1000; i++)
        tx_buffer[total++] = 0;
    if (kd->nav)
    {
        /* "This keydown ends at most class-ms after this header starts." */
        uint32_t ms = (uint32_t)((total - nav_at) * 1000 / FREEDV_FS_8000);
        int cls = mfsk_nav_class_for_ms(ms);
        int16_t *hdr = (int16_t *)malloc((size_t)n_nav * sizeof(int16_t));
        if (hdr && mfsk_nav_tx(hdr, cls) == n_nav)
            for (int i = 0; i < n_nav; i++)
                tx_buffer[nav_at + (size_t)i] = tx_sample_with_gain(hdr[i], tx_gain, &peak_fs);
        free(hdr);
        HLOGD("modem-tx", "NAV tx class=%d (%u ms of keydown, holds %u)", cls, ms, mfsk_nav_class_ms(cls));
    }

    maybe_switch_modem_mode(g_modem, kd->f[0].mode, RX, true);
    key_and_play(g_modem->mode, g_modem->payload_bytes_per_modem_frame + 2,
                 tx_buffer, total, peak_fs);

    free(tx_buffer);
    free(mod_out_short);
    return 0;
}

/* Switch to an action's mode, check its frame size, and read its frames out
 * of the ARQ TX ring into *buf (grown as needed).  0 on success. */
static int read_action_frames(generic_modem_t *modem, const arq_action_t *action,
                              uint8_t **buf, size_t *cap, int *frames_out)
{
    cbuf_handle_t ring = NULL;
    if (action->type == ARQ_ACTION_TX_CONTROL)
        ring = data_tx_buffer_arq_control;
    else if (action->type == ARQ_ACTION_TX_PAYLOAD)
        ring = data_tx_buffer_arq;
    else
        return -1;

    /* Whatever tx_thread's snapshot said: it is taken before the wait for an
     * action, and an action comes only from a running ARQ.  At startup the
     * snapshot said "not ready", the mode stayed, and an MFSK CALL went out as
     * seven raw DATAC16 frames. */
    if (action->mode >= 0 && maybe_switch_modem_mode(modem, action->mode, RX, true) < 0)
        return -1;

    pthread_mutex_lock(&modem_pool_lock);
    size_t frame_size = modem->payload_bytes_per_modem_frame;
    pthread_mutex_unlock(&modem_pool_lock);

    int frames = action->frame_count;
    if (frames < 1) frames = 1;
    if (frames > ARQ_BURST_MAX) frames = ARQ_BURST_MAX;
    size_t total = frame_size * (size_t)frames;

    if (frame_size == 0 || frame_size > INT_BUFFER_SIZE ||
        action->frame_size != frame_size || size_buffer(ring) < total)
        return -1;

    if (*cap < total)
    {
        uint8_t *nb = (uint8_t *)realloc(*buf, total);
        if (!nb)
        {
            HLOGE("modem-tx", "Failed to allocate memory for action TX data");
            return -1;
        }
        *buf = nb;
        *cap = total;
    }
    read_buffer(ring, *buf, total);
    *frames_out = frames;
    return 0;
}

/* Play the pattern on the same clock and with the same relay delay
 * as a coded frame, without changing the modem's current codec. */
static int send_pattern_ack(int pattern_kind)
{
    if (atomic_load(&g_tune_active))
    {
        HLOGW("modem", "TX suppressed: tuning carrier active (send TUNE OFF)");
        return -1;
    }
    int max_samp = mfsk_pattern_max_tx_samples();
    if (max_samp <= 0)
        return -1;

    int16_t  *pat = (int16_t *)malloc((size_t)max_samp * sizeof(int16_t));
    if (!pat)
        return -1;
    int n_pat = mfsk_pattern_tx(pat, pattern_kind);
    if (n_pat <= 0)
    {
        free(pat);
        return -1;
    }

    int samples_head = FREEDV_FS_8000 * TX_HEAD_SILENCE_MS / 1000;
    int samples_tail = FREEDV_FS_8000 * TX_TAIL_SILENCE_MS / 1000;
    size_t total = (size_t)samples_head + (size_t)n_pat + (size_t)samples_tail;

    int32_t *tx_buffer = (int32_t *)malloc(total * sizeof(int32_t));
    if (!tx_buffer)
    {
        free(pat);
        return -1;
    }

    size_t k = 0;
    float tx_gain = tx_gain_now();
    float peak_fs = 0.0f;
    for (int i = 0; i < samples_head; i++) tx_buffer[k++] = 0;
    /* MFSK generator emits int16 passband; scale up to int32 with tx_gain. */
    for (int i = 0; i < n_pat; i++)
        tx_buffer[k++] = tx_sample_with_gain(pat[i], tx_gain, &peak_fs);
    for (int i = 0; i < samples_tail; i++) tx_buffer[k++] = 0;
    free(pat);

    key_and_play(MERCURY_MODE_MFSK, 0, tx_buffer, total, peak_fs);
    free(tx_buffer);
    HLOGD("modem-tx", "Pattern ACK sent (%s)",
          pattern_kind == 1 ? "BREAK" : "ACK");
    return 0;
}

static int send_modulated_data_with_cq_status(generic_modem_t *g_modem,
                                              uint8_t *bytes_in,
                                              int frames_per_burst)
{
    bool is_cq_frame = bytes_in != NULL &&
                       frames_per_burst == 1 &&
                       frame_header_packet_type(bytes_in[0]) == PACKET_TYPE_ARQ_CQ;

    if (is_cq_frame)
        arq_notify_cq_tx_started();

    int rc = send_modulated_data(g_modem, bytes_in, frames_per_burst);

    if (is_cq_frame)
        arq_notify_cq_tx_complete();

    return rc;
}

int receive_modulated_data(generic_modem_t *g_modem, uint8_t *bytes_out, size_t *nbytes_out)
{
    modem_codec_t codec = {0};
    uint64_t epoch = 0;
    size_t nin = 0;
    int input_size = 0;
    bool idle_spin_sleep = false;

    static int frames_received = 0;
    static int16_t *demod_in = NULL;
    static int32_t *buffer_in = NULL;
    static int buffer_size = 0;

    if (!g_modem || !bytes_out || !nbytes_out)
        return -1;

    pthread_mutex_lock(&modem_pool_lock);
    codec = g_modem->codec;
    epoch = modem_freedv_epoch;
    if (!modem_codec_valid(&codec))
    {
        pthread_mutex_unlock(&modem_pool_lock);
        *nbytes_out = 0;
        usleep(RX_IDLE_SLEEP_US);
        return 0;
    }
    input_size = codec.be->n_max_rx_samples(codec.ctx);
    nin = codec.be->nin(codec.ctx);
    pthread_mutex_unlock(&modem_pool_lock);
    
    // Allocate buffers on first call or if size changed
    if (buffer_size < input_size)
    {
        int16_t *new_demod_in = (int16_t *)realloc(demod_in, input_size * sizeof(int16_t));
        int32_t *new_buffer_in = NULL;
        if (!new_demod_in)
        {
            *nbytes_out = 0;
            return -1;
        }
        demod_in = new_demod_in;
        new_buffer_in = (int32_t *)realloc(buffer_in, input_size * sizeof(int32_t));
        if (!new_buffer_in)
        {
            *nbytes_out = 0;
            return -1;
        }
        buffer_in = new_buffer_in;
        buffer_size = input_size;
    }
    if (!demod_in || !buffer_in)
    {
        *nbytes_out = 0;
        return -1;
    }

    // Safety check: nin should not be larger than buffer
    if (nin > (size_t)input_size)
    {
        HLOGE("modem-rx", "RX error: nin=%zu exceeds input_size=%d", nin, input_size);
        *nbytes_out = 0;
        return -1;
    }

    // Read samples only when nin > 0
    // When nin == 0, FreeDV has buffered enough samples and will process internally
    if (nin > 0)
    {
        /* Never block on the capture ring.  The RX test (run_tests_rx) calls
         * this on the main thread, before the modem threads and the shutdown
         * path that wakes the rings exist: a blocking read there sat forever
         * once SIGINT stopped the capture thread, and `mercury -r` never
         * exited.  Come back empty-handed until a whole chunk has arrived. */
        if (size_buffer(capture_buffer) < sizeof(int32_t) * nin)
        {
            *nbytes_out = 0;
            return 0;
        }
        read_buffer(capture_buffer, (uint8_t *) buffer_in, sizeof(int32_t) * nin);

        // converting from s32le to s16le
        for (size_t i = 0; i < nin; i++)
        {
            demod_in[i] = (int16_t)(buffer_in[i] >> 16);
        }
    }

    pthread_mutex_lock(&modem_pool_lock);
    if (g_modem->codec.ctx != codec.ctx || modem_freedv_epoch != epoch)
    {
        pthread_mutex_unlock(&modem_pool_lock);
        *nbytes_out = 0;
        return 0;
    }

    // ALWAYS call rawdata_rx - even when nin==0, freedv processes internal buffers
    *nbytes_out = (size_t)codec.be->rawdata_rx(codec.ctx, bytes_out, demod_in);
    if (nin == 0 && *nbytes_out == 0)
        idle_spin_sleep = true;

    /* No sync gate on the bytes: every backend returns them only for a
     * CRC-valid frame (freedv's data modes set FREEDV_RX_BITS only when the
     * CRC passes), as the decoder workers rely on.  The gate dropped every
     * MFSK frame, whose sync means "a burst is still arriving" and so is
     * clear at the very call that decodes one. */
    int sync = 0;
    float snr_est = 0.0;
    codec.be->get_stats(codec.ctx, &sync, &snr_est);

    if (*nbytes_out > 0)
    {
        frames_received++;
        note_rx_freq_offset(&codec);
        HLOGI("modem-rx", ">>> DECODED FRAME %d: %zu bytes, SNR: %.2f dB",
               frames_received, *nbytes_out, snr_est);
    }

    pthread_mutex_unlock(&modem_pool_lock);
    if (idle_spin_sleep)
        usleep(RX_IDLE_SLEEP_US);
    return 0;
}

typedef struct {
    modem_codec_t codec;   /* bound backend instance for this decoder's mode */
    rx_pair_t *pair;       /* main control and payload only */
    int64_t chunk_end;
    int mode;
    int16_t *demod_in;
    int demod_count;
    int demod_cap;
    uint8_t *bytes_out;
    size_t bytes_cap;
    int last_sync;      /* previous sync state, for change detection */
    int backlog;        /* samples queued behind the chunk being decoded */
    uint16_t listener_seed;  /* applied to a CALL listener, else zero */
    /* Receive diversity: which receiver this decoder hears (0 = the main
     * radio), and the lock of its own instances when it is not the main
     * radio's (NULL: the pool's per-instance locks, modem_inst_lock_for). */
    int branch;
    pthread_mutex_t *own_lock;
} rx_decoder_state_t;

/* The lock that guards the instance this decoder decodes with. */
static pthread_mutex_t *rx_state_lock(const rx_decoder_state_t *state)
{
    return state->own_lock ? state->own_lock : modem_inst_lock_for(state->codec.ctx);
}

/* HARQ Chase soft-combining switch (default ON).  Set MERCURY_HARQ=0 to disable.
 *
 * Default returned to ON (2026-06-18) after the combining was made a
 * non-destructive fallback (freedv_700.c): the RX now decodes the single-shot
 * LLRs FIRST and only adds the retained LLRs and retries on failure, so stale /
 * cross-frame soft info can never corrupt an otherwise-good frame.  Previously
 * combining ran before the decode and broke DATAC15 (synced but 0/227 decode;
 * HARQ-off worked).  Validated on-air with HARQ on: DATAC15 decodes and a uucp
 * transfer reaches Login/Handshake/Sending like HARQ-off / v1.9.9.  The fading
 * Es/No gain (the point of HARQ) is realised when retransmissions of the same
 * frame accumulate; confirm the magnitude on a fading link (Watterson / OTA). */
/* Set by the control plane when it decodes a DATAC16 frame; consumed by the
 * payload plane.  See rx_worker_thread for why. */
static _Atomic bool g_payload_resync_req = false;

static int harq_enabled(void)
{
    const char *e = getenv("MERCURY_HARQ");
    return !(e && e[0] == '0');
}


static void modem_apply_crc_seed(uint16_t seed)
{
    atomic_store(&g_crc_seed_active, seed != 0);
    atomic_store(&g_crc_seed_value, seed);
    atomic_fetch_add(&g_crc_seed_gen, 1);
    /* The session's patterns, too: only its peer's ACK/BREAK count -- at
     * nominal until its first MFSK frame says where it is. */
    mfsk_pattern_set_session(seed);
    mfsk_pattern_set_rx_offset(0.0f);
    pthread_mutex_lock(&modem_pool_lock);
    for (int i = 0; i < modem_mode_pool_n; i++)
    {
        modem_codec_t *c = &modem_mode_pool[i].codec;
        if (!modem_codec_valid(c))
            continue;
        bool control = modem_mode_pool[i].mode == FREEDV_MODE_DATAC16;
        /* The session's own control frames (DISCONNECT, ...) carry a plain
         * CRC, and go on MFSK to a peer below the control mode (arq_fsm.c,
         * session_ctl_mode): MFSK accepts them too. */
        bool plain_ok = control || mercury_mode_is_mfsk(modem_mode_pool[i].mode);
        pthread_mutex_t *l = modem_inst_lock_for(c->ctx);
        pthread_mutex_lock(l);
        if (c->be->set_crc_seed)
            c->be->set_crc_seed(c->ctx, seed, plain_ok);
        if (c->be->harq_reset)
            c->be->harq_reset(c->ctx);
        if (c->be->set_harq)
            c->be->set_harq(c->ctx, !seed && !control && harq_enabled());
        pthread_mutex_unlock(l);
    }
    pthread_mutex_unlock(&modem_pool_lock);
    HLOGD("modem", "session CRC seed %s", seed ? "set" : "cleared");
}
static int rx_decoder_adopt(rx_decoder_state_t *state, modem_codec_t codec, int mode,
                            int max_samples, size_t bytes_cap);

static int rx_decoder_bind_mode(rx_decoder_state_t *state, int mode)
{
    modem_codec_t codec = {0};
    int max_samples = 0;
    size_t bytes_cap = 0;
    bool mode_changed = false;

    if (!state || !is_supported_split_mode(mode))
        return -1;

    pthread_mutex_lock(&modem_pool_lock);
    codec = pooled_codec_for_mode_locked(mode, NULL);
    if (modem_codec_valid(&codec))
    {
        max_samples = codec.be->n_max_rx_samples(codec.ctx);
        bytes_cap = (size_t)(codec.be->bits_per_frame(codec.ctx) / 8);
        mode_changed = state->codec.ctx != codec.ctx || state->mode != mode;
        if (mode_changed)
        {
            /* Stale rxbuf content is harmless -- it won't correlate with a
             * new preamble.  A stale sync is not: a decoder left synced
             * part-way into a frame (switched away mid-burst, or latched
             * onto a foreign one) comes back still demodulating it, and
             * steps over the preamble of the next real frame -- every time,
             * in every mode (test_ofdm_acq).  On air that lost the DATAC17
             * round that came 0.8 s after the receiver moved to its rung:
             * missed live, decoded offline from the recorded audio (SNR 7.3,
             * 6 LDPC iterations).  So a decoder that holds a sync loses it
             * here.  UNSYNC also zeroes its rxbuf, which once starved the
             * preamble normaliser (the was_tx regression); it cost no burst
             * in the test, down to one starting at once, and a decoder not
             * synced is left exactly as it was.
             *
             * PSK never reports a sync, so it always loses what it holds:
             * 60 % of a frame heard before the decoder left its rung, and
             * the first 1.5 s of audio after its return completed it, every
             * time (#628 review), a stale frame taken as fresh. */
            state->demod_count = 0;

            /* HARQ Chase soft-combining on the RX decoder.  Every ARQ burst
             * is one frame per preamble, so each
             * retransmission the IRS sees is a fresh, bit-identical copy of the
             * single in-flight frame — the decoder accumulates their LLRs and
             * auto-clears the residual on CRC success.  Enabled for data modes
             * only (the DATAC16 control plane carries non-identical frames).
             * Reset on every bind so a pooled instance never combines a stale
             * failed frame with a different payload after a mode excursion.
             * Backends without HARQ leave these hooks NULL.
             *
             * These mutate the instance, so they need its lock, not just the
             * pool's.  Nested pool->instance, the documented order. */
            pthread_mutex_t *bl = modem_inst_lock_for(codec.ctx);
            pthread_mutex_lock(bl);
            int held = 0;
            float snr_unused;
            if (codec.be->get_stats)
                codec.be->get_stats(codec.ctx, &held, &snr_unused);
            if ((held || mercury_mode_is_psk(mode)) && codec.be->unsync)
                codec.be->unsync(codec.ctx);
            if (codec.be->harq_reset)
                codec.be->harq_reset(codec.ctx);
            if (codec.be->set_harq)
                codec.be->set_harq(codec.ctx, harq_enabled() && mode != FREEDV_MODE_DATAC16 &&
                                              !atomic_load(&g_crc_seed_active));
            pthread_mutex_unlock(bl);
        }
    }
    pthread_mutex_unlock(&modem_pool_lock);

    if (!modem_codec_valid(&codec) || max_samples <= 0 || bytes_cap == 0)
        return -1;
    return rx_decoder_adopt(state, codec, mode, max_samples, bytes_cap);
}

/* Size the decoder's buffers for `codec` and make it the one decoded with. */
static int rx_decoder_adopt(rx_decoder_state_t *state, modem_codec_t codec, int mode,
                            int max_samples, size_t bytes_cap)
{
    if (state->demod_cap < max_samples)
    {
        int16_t *new_demod = (int16_t *)realloc(state->demod_in, (size_t)max_samples * sizeof(int16_t));
        if (!new_demod)
            return -1;
        state->demod_in = new_demod;
        state->demod_cap = max_samples;
    }

    if (state->bytes_cap < bytes_cap)
    {
        uint8_t *new_bytes = (uint8_t *)realloc(state->bytes_out, bytes_cap);
        if (!new_bytes)
            return -1;
        state->bytes_out = new_bytes;
        state->bytes_cap = bytes_cap;
    }

    state->codec = codec;
    state->mode = mode;
    return 0;
}

static void rx_decoder_dispose(rx_decoder_state_t *state)
{
    if (!state)
        return;
    free(state->demod_in);
    free(state->bytes_out);
    memset(state, 0, sizeof(*state));
}

static int rx_decoder_target_chunk_samples(const rx_decoder_state_t *state)
{
    int nin = 0;

    if (!state || !modem_codec_valid(&state->codec))
        return RX_DECODE_CHUNK_SAMPLES;

    /* nin() reads the demodulator's mutable state, so it must take the same
     * lock the decode takes -- the INSTANCE lock.  Reading it under the pool
     * lock instead would leave it unsynchronised against
     * send_modulated_data(), which holds the instance lock while modulating on
     * the very same context when TX and this decoder share a mode. */
    pthread_mutex_t *ilock = rx_state_lock(state);
    pthread_mutex_lock(ilock);
    nin = state->codec.be->nin(state->codec.ctx);
    pthread_mutex_unlock(ilock);

    if (nin < RX_DECODE_CHUNK_SAMPLES)
        nin = RX_DECODE_CHUNK_SAMPLES;
    return nin;
}

static void process_received_frame(const uint8_t *data,
                                   size_t nbytes_out,
                                   size_t frame_bytes,
                                   bool arq_policy_ready,
                                   float snr_est,
                                   int mode,
                                   bool seeded,
                                   uint16_t listener_seed,
                                   uint32_t age_ms,
                                   float fade_db)
{
    size_t payload_nbytes;
    int frame_type;

    if (!data || nbytes_out < 2)
        return;

    payload_nbytes = nbytes_out - 2;
    if (payload_nbytes == 0)
        return;

    tnc_send_sn(snr_est);   /* the bitrate is published by the decoder, see publish_link_bitrate() */

    /* The session's seeded CRC: a carousel frame, whatever its bytes say. */
    if (seeded)
    {
        if (arq_policy_ready)
            arq_handle_carousel_frame(data, nbytes_out, mode,
                                      ARQ_MODE_IS_CONTROL(mode), snr_est, age_ms, fade_db, listener_seed);
        return;
    }

    frame_type = parse_frame_header((const uint8_t *)data, payload_nbytes, NULL);

    switch (frame_type)
    {
    case PACKET_TYPE_ARQ_CALL:    /* 1.9.x: logged if it is for us, not answered */
    case PACKET_TYPE_ARQ_CALL2:
        if (arq_policy_ready)
            arq_handle_incoming_connect_frame((uint8_t *)data, payload_nbytes, snr_est, mode, age_ms);
        break;
    case PACKET_TYPE_ARQ_CQ:
        if (arq_policy_ready)
            arq_handle_incoming_cq_frame((uint8_t *)data, payload_nbytes);
        break;
    case PACKET_TYPE_ARQ_CONTROL:
    case PACKET_TYPE_ARQ_DATA:
        if (arq_policy_ready)
            arq_handle_incoming_frame((uint8_t *)data, payload_nbytes, snr_est);
        break;
    case PACKET_TYPE_BROADCAST_CONTROL:
    case PACKET_TYPE_BROADCAST_DATA:
    {
        size_t expect_bcast = atomic_load(&broadcast_frame_size);
        if (expect_bcast > 0 && payload_nbytes != expect_bcast)
        {
            HLOGD("modem-rx", "Discarding broadcast frame: size %zu != expected %zu",
                  payload_nbytes, expect_bcast);
            break;
        }
        broadcast_rx_frame((const uint8_t *)data, payload_nbytes, mode, snr_est);
        break;
    }
    case PACKET_TYPE_STATION:
    {
        /* Whatever the decoder and its size: a beacon describes itself, and
         * the ones on DATAC16 and MFSK are heard by the control decoder and
         * the call listeners, at any listen mode. */
        broadcast_rx_frame((const uint8_t *)data, payload_nbytes, mode, snr_est);
        /* Another station's ID (#754): IDHEARD to a host that asked. */
        char id_call[STATION_ID_CALL_MAX + 1];
        if (frame_header_extension(data[0]) == STATION_ID_LAYOUT &&
            station_id_parse((const uint8_t *)data, payload_nbytes, id_call) == 0)
            arq_station_id_heard(id_call, snr_est);
        break;
    }
    default:
        HLOGW("modem-rx", "Unknown frame type received");
        break;
    }

    HLOGD("modem-rx", "Frame rx bytes=%zu type=%d frame_bytes=%zu",
          payload_nbytes, frame_type, frame_bytes);
}

/* --- Passive monitor reporter --------------------------------------------
 *
 * Monitor mode decodes every Mercury mode in parallel and reports each
 * CRC-valid frame to the host as a "MONITOR ..." line on the control port
 * (VARA-monitor style).  It is read-only: the monitor decoders are separate
 * instances that never feed the ARQ FSM, so nothing is acknowledged and the
 * transmitter is never keyed on account of what is heard here.  Frame parsing
 * and reporting live in monitor_frame.c so the path is unit-testable. */

/* The BW2300 modes: control, the payload ladder up to 16-QAM, DATAC13 and
 * the MFSK floor.  A subset of the persistent pool (init_mode_pool_locked):
 * the BW500 and BW2750 rungs, MFSK2K, PSKC and the 64-QAM rung 7 are not
 * monitored, as each monitored mode is a decoder of its own. */
static const int monitor_modes[] = {
    FREEDV_MODE_DATAC16, FREEDV_MODE_DATAC15, FREEDV_MODE_DATAC13,
    FREEDV_MODE_DATAC4,  FREEDV_MODE_DATAC3,  FREEDV_MODE_DATAC1,
    FREEDV_MODE_DATAC17, FREEDV_MODE_QAM16C2, MERCURY_MODE_MFSK,
    MERCURY_MODE_PSK3,                         /* BW2300/BW2750 rung 2 */
};
#define MONITOR_MODE_COUNT (sizeof(monitor_modes) / sizeof(monitor_modes[0]))

static void rx_decoder_consume_chunk(rx_decoder_state_t *state,
                                     const int16_t *samples, int sample_count,
                                     bool arq_policy_ready,
                                     rx_metrics_accum_t *metrics,
                                     bool monitor);

/* --- Parallel decode: one worker per plane ------------------------------
 *
 * The control and payload decoders hold different freedv instances (control is
 * DATAC16; the payload ladder never includes it), and since the pool lock was
 * split they no longer exclude each other -- so there is no reason to run them
 * one after the other on a single core.  rx_thread now dispatches: it reads
 * capture_buffer once and writes the SAME samples into a ring per plane, and
 * these workers drain their own ring.
 *
 * The fan-out is here rather than in audioio because capture_buffer has four
 * writers (null/fifo/sock/ALSA) plus a SHM mode whose writer is another
 * process entirely -- there is no single place down there to tee.
 *
 * Rings are cbuf_handle_t like every other audio path in the tree. */

/* --- Receive diversity: an extra receiver's frame's age ------------------
 *
 * An extra receiver's frame is older than its decoder says by that
 * receiver's delay behind the main radio, and the age is what ARQ times its
 * answer from: the carousel anchors S's slots on now - age (car_on_frame),
 * a lingering S its DISCONNECT (car_linger_slot), the callee its ACCEPT's
 * go-ahead (call_too_late).  A delay estimated wrong moves that answer by
 * the error.  specs/turns (CarouselTurns, EE/EL) shows the turn rules hold
 * for an error up to M's guard either way and break at twice it, and the
 * explorer on carousel.c (tests/sim, CAR_DIV) that any early error keys S
 * before the slot M keeps for it, while late ones up to 1.3 s (OFDM) stay
 * inside it.  docs/RX-DIVERSITY.md has the runs.
 *
 * So the estimate is the LOWEST of the recent measurements less a margin:
 * while the delay stays within its recent range the error is never early,
 * and at most (highest - lowest) + margin late.  A frame is answered on
 * that estimate only when the bound is within DIV_ANCHOR_EPS_MS, well
 * inside M's 700 ms guard, and the frame's true age (reported age plus the
 * bound) is within its mode's decode bound.  Otherwise it goes up as decoded
 * just too late: its data is taken, it is not answered (the carousel's
 * rx_late, a late CALL), which every consumer already handles.  It costs
 * the gain where the delay is unknown -- an extra receiver the main radio
 * never matches -- and keeps the turn timing what the main radio's is. */
#define DIV_ANCHOR_MIN_PAIRS RXDIV_ANCHOR_MIN_PAIRS  /* measurements before its frames are timed */
#define DIV_ANCHOR_MARGIN_MS RXDIV_ANCHOR_MARGIN_MS  /* the estimate this far under the lowest    */
#define DIV_ANCHOR_EPS_MS    300    /* the most the estimate may be off (late)   */

/* Whether an extra receiver's frame can be answered, and the age it goes up
 * with (*age_out): its own decoder's age plus the estimate when it can,
 * past its mode's decode bound when it cannot (data only), with the reason
 * in *why.  Decided before the duplicate filter sees the frame, which needs
 * to know (rxdiv_admit_ex: a data-only copy does not swallow the main
 * radio's). */
static bool div_frame_age(int branch, int fmode, uint32_t age_ms, uint32_t *age_out,
                          const char **why)
{
    int32_t lo, hi;
    int n = rxdiv_branch_delay_range(branch, &lo, &hi);
    /* Signed throughout: an extra receiver can be AHEAD of the main radio
     * (same-host RTP, or the main path's own latency such as the impulse
     * blanker's), and taking that as 0 would time its frames early. */
    int64_t est = (int64_t)lo - DIV_ANCHOR_MARGIN_MS;
    int64_t err_max = (int64_t)hi - est;          /* spread + margin */
    int64_t late = (int64_t)age_ms + est;         /* the age it goes up with */
    int64_t bound = car_decode_bound_ms(fmode);
    bool timed = n >= DIV_ANCHOR_MIN_PAIRS && err_max <= DIV_ANCHOR_EPS_MS &&
                 late >= 0 && (int64_t)age_ms + hi <= bound;
    *why = timed ? NULL
         : n < DIV_ANCHOR_MIN_PAIRS ? "delay not measured yet"
         : err_max > DIV_ANCHOR_EPS_MS ? "delay too uncertain"
         : late < 0 ? "decoded ahead of the main radio"
         : "too late";
    *age_out = (uint32_t)(timed || late > bound ? late : bound + 1);
    return timed;
}

/* --- Receive diversity: the extra receiver's own decoder instances -------
 *
 * The extra receiver's workers mirror the main radio's planes (control,
 * payload, the two MFSK call listeners) and decode whatever mode their main
 * counterpart is on, but never with the pool's instances: a codec holds the
 * frame it is demodulating, and two audio streams through one instance would
 * corrupt both.  So each such worker keeps its own instances, opened the
 * first time its plane needs a mode and configured as the pool's are.  Only
 * that worker touches them, under one lock of its own (not
 * modem_inst_lock_other, which every monitor and listener instance shares and
 * would serialise a whole second set of decoders behind it).
 *
 * The session's CRC seed and HARQ rules reach them as they reach the pool
 * (modem_apply_crc_seed), through g_crc_seed_gen. */
#define DIV_POOL_MAX 24
typedef struct {
    int           mode;
    modem_codec_t codec;
} div_slot_t;

typedef struct {
    div_slot_t      slot[DIV_POOL_MAX];
    int             n;
    uint32_t        seed_gen;   /* the g_crc_seed_gen last applied */
    uint16_t        seed;       /* as applied, even if dispatch has moved on */
    bool            listener;
    pthread_mutex_t lock;
} div_pool_t;

/* The session's seed and HARQ, as modem_apply_crc_seed sets them on the
 * pool.  Caller holds p->lock. */
static void div_apply_session_locked(div_slot_t *sl, uint16_t seed)
{
    const modem_backend_t *be = sl->codec.be;
    void *ctx = sl->codec.ctx;
    bool control = sl->mode == FREEDV_MODE_DATAC16;
    bool plain_ok = control || mercury_mode_is_mfsk(sl->mode);
    if (be->set_crc_seed)
        be->set_crc_seed(ctx, seed, plain_ok);
    if (be->harq_reset)
        be->harq_reset(ctx);
    if (be->set_harq)
        be->set_harq(ctx, !seed && !control && harq_enabled());
}

/* This worker's instance for `mode`, opened on first use; invalid when the
 * mode cannot be opened. */
static modem_codec_t div_pool_get(div_pool_t *p, int mode)
{
    uint32_t gen = atomic_load(&g_crc_seed_gen);
    if (gen != p->seed_gen)
    {
        p->seed = (uint16_t)atomic_load(&g_crc_seed_value);
        pthread_mutex_lock(&p->lock);
        for (int i = 0; i < p->n; i++)
            div_apply_session_locked(&p->slot[i], p->seed);
        pthread_mutex_unlock(&p->lock);
        p->seed_gen = gen;
    }
    for (int i = 0; i < p->n; i++)
        if (p->slot[i].mode == mode)
            return p->slot[i].codec;
    if (!is_supported_split_mode(mode) || p->n >= DIV_POOL_MAX)
        return (modem_codec_t){0};

    const modem_backend_t *be = backend_for_mode(mode);
    void *ctx = be ? be->open(mode) : NULL;
    if (!ctx)
    {
        HLOGW("modem-rx", "extra receiver: could not open %s", mode_name_from_enum(mode));
        return (modem_codec_t){0};
    }
    if (be->configure)
        be->configure(ctx, g_pool_frames_per_burst, 0);
    div_slot_t *sl = &p->slot[p->n++];
    sl->mode = mode;
    sl->codec.be = be;
    sl->codec.ctx = ctx;
    pthread_mutex_lock(&p->lock);
    div_apply_session_locked(sl, p->seed);
    pthread_mutex_unlock(&p->lock);
    return sl->codec;
}

static void div_pool_close(div_pool_t *p)
{
    for (int i = 0; i < p->n; i++)
        p->slot[i].codec.be->close(p->slot[i].codec.ctx);
    p->n = 0;
}

typedef struct {
    rx_decoder_state_t  state;
    cbuf_handle_t       ring;         /* int16 samples from the dispatcher   */
    pthread_t           tid;
    _Atomic int         mode;         /* plane's mode, set by the dispatcher */
    /* When valid, decode with this instance instead of the pooled one for the
     * mode.  The MFSK call listener uses its own, so it never shares decoder
     * state with the payload plane, which uses the pooled MFSK instance in a
     * session. */
    modem_codec_t       own_codec;
    /* The MFSK call listener's second instance, for the 500 Hz floor
     * (MERCURY_MODE_MFSK_N32): it decodes with whichever its mode names. */
    modem_codec_t       own_narrow;
    _Atomic int         accept_floor; /* which CALL listener may also decode a seeded round */
    /* Honour g_payload_resync_req.  Exactly one worker may: the flag is taken
     * with atomic_exchange, so a second consumer would steal the payload
     * plane's resync. */
    bool                takes_payload_resync;
    /* A passive monitor decoder: decoded frames go to the host (MONITOR line)
     * instead of the ARQ FSM, and this worker never feeds link metrics or
     * bitrate/SRN telemetry. */
    bool                monitor;
    /* Receive diversity: an extra receiver's worker decodes with its own
     * instances (div_pool_get) for whatever mode it is set to. */
    div_pool_t         *div;
    _Atomic bool        running;
    _Atomic bool        flush_req;    /* dispatcher asks: drop what you hold  */
    /* ...and the codec's sync with it: the frame it has part demodulated
     * (flush_req alone leaves that in the codec, and the rest of the frame
     * still completes it).  Set together with flush_req. */
    _Atomic bool        unsync_req;
    /* Metrics this plane observed since the dispatcher last drained them.
     * Merged with max() exactly as the single-threaded path did -- an unsynced
     * decoder reports a low estimate, so max() naturally reports whichever
     * plane is actually hearing something. */
    pthread_mutex_t     mlock;
    rx_metrics_accum_t  metrics;
    /* Set by the dispatcher each chunk; read by the worker. */
    _Atomic bool        policy_ready;
    _Atomic long        dropped_samples;  /* ring overflow, logged not fatal */
    long                dbg_samples;      /* diagnosis: samples consumed        */
} rx_worker_t;

static void rx_worker_publish_metrics(rx_worker_t *w, const rx_metrics_accum_t *m)
{
    pthread_mutex_lock(&w->mlock);
    rx_metrics_merge(&w->metrics, m);
    pthread_mutex_unlock(&w->mlock);
}

/* Drain this plane's metrics into out, then reset. */
static void rx_worker_take_metrics(rx_worker_t *w, rx_metrics_accum_t *out)
{
    pthread_mutex_lock(&w->mlock);
    rx_metrics_merge(out, &w->metrics);
    memset(&w->metrics, 0, sizeof(w->metrics));
    pthread_mutex_unlock(&w->mlock);
}

/* Frames a CALL decoder has locked onto but not decoded yet: the control plane
 * (DATAC16) and the two MFSK call listeners, one slot each.  since_ms is when
 * the lock started, 0 when there is none.  Diagnostic only: the host's
 * LISTEN OFF handler reads it, so a scanner hop that cuts a CALL off shows in
 * the log (modem_rx_frame_in_flight).  A lock can also be noise.
 * A LISTEN OFF with no session after it flushes all three (arq.c counts each
 * spell of listening that ends, and the RX loop flushes when the count
 * moves): the frame is lost on the LISTEN OFF itself, whatever the host does
 * next. */
enum { RX_INFLIGHT_CTRL, RX_INFLIGHT_LISTEN, RX_INFLIGHT_LISTEN_ALT, RX_INFLIGHT_SC,
       RX_INFLIGHT_SC_ALT, RX_INFLIGHT_SLOTS };
static _Atomic uint64_t g_rx_inflight_since_ms[RX_INFLIGHT_SLOTS];
static _Atomic uint64_t g_rx_inflight_heard_ms[RX_INFLIGHT_SLOTS];   /* its decoder's last report */
static _Atomic int      g_rx_inflight_mode[RX_INFLIGHT_SLOTS];

static void rx_inflight_note(int slot, int mode, const rx_metrics_accum_t *m, uint64_t now)
{
    uint64_t since = atomic_load(&g_rx_inflight_since_ms[slot]);
    uint64_t heard = atomic_load(&g_rx_inflight_heard_ms[slot]);
    uint64_t next = rx_inflight_next(since, heard, m->reported, m->sync != 0, m->frame_decoded, now);
    if (m->reported)
        atomic_store(&g_rx_inflight_heard_ms[slot], now);
    if (next == since)
        return;
    if (!since)
        atomic_store(&g_rx_inflight_mode[slot], mode);
    atomic_store(&g_rx_inflight_since_ms[slot], next);
}

/* A slot locked onto a frame that can hold a scanning host: any but the
 * 500 Hz MFSK, whichever slot it sits in (the listen floor at BW500, the
 * second listener above it).  Its carrier sense held a false lock for a whole
 * 27 s frame twice in 9 minutes on the real 40 m band (7050 kHz), where the
 * control plane and the 1 kHz MFSK held none; a CALL on it gets its PENDING
 * when it decodes. */
static bool rx_inflight_call(int slot)
{
    return atomic_load(&g_rx_inflight_since_ms[slot]) != 0 &&
           mercury_mode_mfsk_geom(atomic_load(&g_rx_inflight_mode[slot])) != MERCURY_MODE_MFSK_N32;
}

bool modem_rx_frame_in_flight(const char **mode_name, uint64_t *for_ms)
{
    uint64_t now = monotonic_ms();
    uint64_t oldest = 0;
    int mode = -1;
    for (int i = 0; i < RX_INFLIGHT_SLOTS; i++)
    {
        uint64_t since = atomic_load(&g_rx_inflight_since_ms[i]);
        if (since && (oldest == 0 || since < oldest))
        {
            oldest = since;
            mode = atomic_load(&g_rx_inflight_mode[i]);
        }
    }
    if (oldest == 0)
        return false;
    if (mode_name)
        *mode_name = mode_name_from_enum(mode);
    if (for_ms)
        *for_ms = now > oldest ? now - oldest : 0;
    return true;
}

/* Bind a worker's own codec instance (see rx_worker_t.own_codec). */
static int rx_decoder_bind_own(rx_decoder_state_t *state, modem_codec_t codec, int mode)
{
    if (state->codec.ctx == codec.ctx && state->mode == mode)
        return 0;
    int max_samples = codec.be->n_max_rx_samples(codec.ctx);
    size_t bytes_cap = (size_t)(codec.be->bits_per_frame(codec.ctx) / 8);
    if (max_samples <= 0 || bytes_cap == 0)
        return -1;
    /* The codec left behind keeps what it holds until this worker binds it
     * again: an MFSK listener swapping floors at a BW change would come back
     * to the other floor's half-heard CALL.  Drop it now, whichever of the
     * swap's flush and this bind runs first. */
    if (modem_codec_valid(&state->codec) && state->codec.ctx != codec.ctx &&
        state->codec.be->unsync)
    {
        pthread_mutex_t *rl = rx_state_lock(state);
        pthread_mutex_lock(rl);
        state->codec.be->unsync(state->codec.ctx);
        pthread_mutex_unlock(rl);
    }
    state->demod_count = 0;
    return rx_decoder_adopt(state, codec, mode, max_samples, bytes_cap);
}

static void *rx_worker_thread(void *arg)
{
    rx_worker_t *w = (rx_worker_t *)arg;
    int seed_mode = -1;
    int16_t *buf = NULL;
    int cap = 0;

    while (atomic_load(&w->running) && !mercury_stop)
    {
        if (atomic_load(&w->flush_req))
        {
            /* Take the request before clearing the ring. A second flush
             * during the clear must not be erased by a late acknowledgement:
             * queued samples could then straddle two capture epochs. */
            atomic_store(&w->flush_req, false);
            /* A PSK decoder always drops its frame here: it reports no sync
             * for anything else to drop it by, and the audio after the flush
             * (our own keydown's end) would complete it as a fresh one. */
            bool unsync = atomic_exchange(&w->unsync_req, false) ||
                          mercury_mode_is_psk(w->state.mode);
            void (*drop)(void *) = !modem_codec_valid(&w->state.codec) ? NULL
                                 : unsync ? w->state.codec.be->unsync
                                 : w->state.codec.be->flush;
            if (drop)
            {
                pthread_mutex_t *rl = rx_state_lock(&w->state);
                pthread_mutex_lock(rl);
                drop(w->state.codec.ctx);
                pthread_mutex_unlock(rl);
            }
            clear_buffer(w->ring);
            w->state.demod_count = 0;   /* owned by this thread */
            continue;                  /* recheck before taking new input */
        }

        int mode = atomic_load(&w->mode);
        modem_codec_t own = mercury_mode_mfsk_geom(mode) == MERCURY_MODE_MFSK_N32 &&
                            modem_codec_valid(&w->own_narrow)
                          ? w->own_narrow : w->own_codec;
        int bound;
        if (w->div)
        {
            /* An extra receiver's plane: its own instance for the mode.  One
             * it comes back to may hold a failed frame's soft information
             * from before, which the pool's bind clears; so here too. */
            own = div_pool_get(w->div, mode);
            w->state.listener_seed = w->div->listener ? w->div->seed : 0;
            void *was = w->state.codec.ctx;
            bound = modem_codec_valid(&own) ? rx_decoder_bind_own(&w->state, own, mode) : -1;
            if (bound == 0 && was != own.ctx && own.be->harq_reset)
            {
                pthread_mutex_lock(&w->div->lock);
                own.be->harq_reset(own.ctx);
                pthread_mutex_unlock(&w->div->lock);
            }
        }
        else
            bound = modem_codec_valid(&own)
                  ? rx_decoder_bind_own(&w->state, own, mode)
                  : rx_decoder_bind_mode(&w->state, mode);
        if (bound < 0)
        {
            usleep(100000);
            continue;
        }

        /* Drop a sync the payload decoder picked up off a control burst.
         *
         * Both planes are fed the same audio, so while the peer transmits
         * DATAC16 the payload (DATAC15) correlator can trial-sync on it and
         * stay latched.  When the peer's first real DATA burst then arrives,
         * the decoder demodulates it against that stale estimate: measured as
         * rx_status=SYNC|BIT_ERRORS with an SNR estimate of ~5 dB on a burst
         * that reads ~18 dB once the decoder acquires it cleanly (issue #223).
         * The answerer therefore missed the caller's first DATA burst on most
         * transfers, and enough in a row to fail outright ~8% of the time.
         *
         * Only the control plane raises this, and only on a frame it actually
         * decoded, so a burst the payload decoder is legitimately mid-way
         * through is never interrupted: a real DATA burst does not decode as
         * DATAC16.  UNSYNC also zeroes freedv's rxbuf, which the comments in
         * rx_decoder_bind_mode warn starves the preamble normalizer -- but
         * that costs ~770 ms of audio to refill and the peer's data burst
         * follows its control burst by longer than that (it has to key up,
         * and the ARQ guard interval sits in between). */
        if (w->takes_payload_resync &&
            atomic_exchange(&g_payload_resync_req, false))
        {
            /* Not an MFSK or PSK payload decoder: neither has a trial sync
             * on DATAC16 to drop, and each holds the frame it is receiving,
             * so an UNSYNC here could lose a payload frame already in it. */
            if (modem_codec_valid(&w->state.codec) && w->state.codec.be->unsync &&
                !mercury_mode_is_mfsk(w->state.mode) && !mercury_mode_is_psk(w->state.mode))
            {
                pthread_mutex_t *rl = rx_state_lock(&w->state);
                pthread_mutex_lock(rl);
                w->state.codec.be->unsync(w->state.codec.ctx);
                pthread_mutex_unlock(rl);
            }
            w->state.demod_count = 0;
        }

        int want = rx_decoder_target_chunk_samples(&w->state);
        size_t have = size_buffer(w->ring) / sizeof(int16_t);
        if (have < (size_t)want)
        {
            /* read_buffer blocks when empty, so this only spins while the
             * dispatcher is mid-write; keep it cheap. */
            usleep(2000);
            continue;
        }

        if (cap < want)
        {
            int16_t *nb = (int16_t *)realloc(buf, sizeof(int16_t) * (size_t)want);
            if (!nb)
            {
                HLOGE("modem-rx", "decoder worker: out of memory for %d samples", want);
                usleep(100000);
                continue;
            }
            buf = nb;
            cap = want;
        }

        read_buffer(w->ring, (uint8_t *)buf, sizeof(int16_t) * (size_t)want);
        /* What waits behind this chunk: with the rest of the chunk and the
         * decoder's own buffer, how long ago a frame decoded now ended. */
        rx_pair_t *pair = w->state.pair;
        int64_t head = pair ? atomic_load(&pair->head) : 0;
        w->state.backlog = (int)(size_buffer(w->ring) / sizeof(int16_t));
        w->state.chunk_end = pair ? rx_pair_chunk_end(pair, head, w->state.backlog) : 0;
#ifdef ARQ_TRACE_ENABLED
        w->dbg_samples += want;
        if (w->dbg_samples >= 8000) {
            ARQ_TRACE(ARQ_TR_DROP, (uint8_t)(w->state.mode & 0xff), 0,
                      (uint16_t)(w->dbg_samples / 100));
            w->dbg_samples = 0;
        }
#endif

        /* The CALL listeners own their codecs, outside the pool updated
         * by modem_apply_crc_seed. Change just the CRC check, without
         * flushing a CALL in progress. Plain CALLs still count. */
        if (!w->monitor && !w->div && modem_codec_valid(&own) && own.be->set_crc_seed)
        {
            bool correct = mode != MERCURY_MODE_MFSK_N32 || modem_codec_valid(&w->own_narrow);
            uint16_t seed = correct && mode == atomic_load(&w->accept_floor)
                          ? (uint16_t)atomic_load(&g_crc_seed_value) : 0;
            if (mode != seed_mode || seed != w->state.listener_seed)
            {
                pthread_mutex_t *rl = rx_state_lock(&w->state);
                pthread_mutex_lock(rl);
                own.be->set_crc_seed(own.ctx, seed, 1);
                pthread_mutex_unlock(rl);
                seed_mode = mode;
                w->state.listener_seed = seed;
            }
        }

        rx_metrics_accum_t m = {0};
        rx_decoder_consume_chunk(&w->state, buf, want,
                                 atomic_load(&w->policy_ready),
                                 &m, w->monitor);
        rx_worker_publish_metrics(w, &m);
    }

    free(buf);
    HLOGI("modem-rx", "decoder worker exit (mode=%d)", atomic_load(&w->mode));
    return NULL;
}

static void rx_decoder_consume_chunk(rx_decoder_state_t *state,
                                     const int16_t *samples,
                                     int sample_count,
                                     bool arq_policy_ready,
                                     rx_metrics_accum_t *metrics,
                                     bool monitor)
{
    int guard = 0;

    if (!state || !modem_codec_valid(&state->codec) || !state->demod_in || !state->bytes_out ||
        !samples || sample_count <= 0)
    {
        /* Silent drop: the worker has already read this audio off its ring, so
         * a decoder parked here consumes the whole stream and reports nothing
         * at all -- indistinguishable from a dead channel unless traced. */
        ARQ_TRACE(ARQ_TR_DROP, 0xfe,
                  (uint8_t)((state && modem_codec_valid(&state->codec) ? 1 : 0) |
                            (state && state->demod_in  ? 2 : 0) |
                            (state && state->bytes_out ? 4 : 0) |
                            (samples ? 8 : 0)),
                  (uint16_t)(sample_count > 0 ? sample_count : 0));
        return;
    }

    /* Feed the chunk in demod-buffer-sized pieces and run one decode step per
     * iteration.  Two invariants matter:
     *  - Never truncate or drop accumulated samples: a chunk larger than this
     *    decoder's buffer is fed in pieces, not clipped (the old code dropped
     *    the leading samples, corrupting an in-flight packet).  The shared
     *    capture chunk is sized to the larger of the control (DATAC16) and
     *    payload (DATAC15) geometries, so the smaller-buffer decoder would
     *    otherwise lose its frame start and never sync.
     *  - Decode even when demod_in is full (space==0): freedv_nin()==0 means
     *    freedv has buffered a full frame internally and produces it WITHOUT
     *    consuming our input, so freedv_rawdatarx must still be called.  The old
     *    "space<=0 -> break" skipped that call, wedging the payload decoder with
     *    a permanently full buffer that never drained — DATAC15 frames were
     *    never delivered (B got 0 bytes while the control decoder, whose frames
     *    fit in one feed, worked). */
    int fed = 0;
    while (guard++ < 256)
    {
        int space = state->demod_cap - state->demod_count;
        if (space > 0 && fed < sample_count)
        {
            int feed = sample_count - fed;
            if (feed > space)
                feed = space;
            memcpy(state->demod_in + state->demod_count, samples + fed,
                   (size_t)feed * sizeof(int16_t));
            state->demod_count += feed;
            fed += feed;
        }

        int nin = 0;
        int sync = 0;
        int rx_status = 0;
        float snr_est = 0.0f;
        size_t nbytes_out = 0;

        /* Per-instance, not the pool lock: this holds the lock across
         * rawdata_rx() below, and the control and payload decoders always hold
         * different instances, so they must not exclude each other.
         * state->codec is owned by this decoder (set by rx_decoder_bind_mode
         * from the same thread), so reading it here needs no pool lock. */
        pthread_mutex_t *ilock = rx_state_lock(state);
        pthread_mutex_lock(ilock);
        if (!modem_codec_valid(&state->codec))
        {
            pthread_mutex_unlock(ilock);
            break;
        }
        const modem_backend_t *be = state->codec.be;
        void *ctx = state->codec.ctx;

        /* Signed position before this decode, including any unconsumed
         * input from the previous chunk. Only the owner touches the codec. */
        int64_t pos = state->chunk_end - state->demod_count - (sample_count - fed);
        if (state->pair && pos > 0 && be == &modem_backend_ctl)
        {
            int64_t end = atomic_load(&state->pair->psk3_end);
            if (end) modem_ctl_after_psk3(ctx, pos - end);
        }
        nin = be->nin(ctx);
        if (nin < 0 || nin > state->demod_count)
        {
            /* backend needs more samples than we hold: feed the rest of the
             * chunk if any remains, otherwise this chunk is consumed. */
            rx_status = be->get_rx_status(ctx);
            be->get_stats(ctx, &sync, &snr_est);
            pthread_mutex_unlock(ilock);
            rx_metrics_update(metrics, sync, snr_est, rx_status, false);
            if (fed >= sample_count)
                break;
            continue;
        }

        /* Count every decode attempt, not just the ones that produce something.
         * A plane that is fed but never reaches this call is indistinguishable
         * from one that decodes and never acquires, unless both are counted. */
        {
            static _Atomic unsigned rx_calls[2];
            unsigned idx = (state->mode == FREEDV_MODE_DATAC16) ? 0u : 1u;
            unsigned c = atomic_fetch_add(&rx_calls[idx], 1u) + 1u;
            if ((c % 64) == 1)
                ARQ_TRACE(ARQ_TR_TX_END, (uint8_t)(state->mode & 0xff),
                          (uint8_t)(nin & 0xff), (uint16_t)c);
        }
        nbytes_out = (size_t)be->rawdata_rx(ctx, state->bytes_out, state->demod_in);
        /* The mode the frame came on: the control codec decodes two. */
        int fmode = nbytes_out > 0 && be->rx_mode ? be->rx_mode(ctx) : state->mode;
        float fade_db = nbytes_out > 0 && be->rx_fade_db ? be->rx_fade_db(ctx) : 0.0f;
        /* The main radio's frames set the link's telemetry; an extra
         * receiver's decoders, like the monitors, only deliver frames. */
        bool main_path = !monitor && state->branch == 0;
        if (nbytes_out > 0 && main_path)
        {
            publish_link_bitrate(&state->codec, state->mode);
            note_rx_freq_offset(&state->codec);
        }
        if (nin > 0)
        {
            state->demod_count -= nin;
            if (state->demod_count > 0)
            {
                memmove(state->demod_in,
                        state->demod_in + nin,
                        (size_t)state->demod_count * sizeof(int16_t));
            }
        }

        rx_status = be->get_rx_status(ctx);
        be->get_stats(ctx, &sync, &snr_est);
        bool seeded = nbytes_out > 0 && be->rx_crc_seeded && be->rx_crc_seeded(ctx);
        if (seeded && fmode == MERCURY_MODE_PSK3 && state->pair && pos > 0)
            atomic_store(&state->pair->psk3_end, pos + nin);
        if (nbytes_out > 0 && main_path)
            note_peer_pattern_offset(&state->codec, state->mode, seeded);
        pthread_mutex_unlock(ilock);

        /* Diagnosis: what the decoder actually saw.  sync, the status bits and
         * the SNR estimate together say whether a burst was heard at all, was
         * acquired and failed, or never arrived. */
        if (ARQ_TRACE_ON && (sync || rx_status || nbytes_out))
            ARQ_TRACE(ARQ_TR_DECODE, (uint8_t)(state->mode & 0xff),
                      (uint8_t)((sync ? 1 : 0) | (rx_status << 1)),
                      (uint16_t)(nbytes_out ? nbytes_out
                                            : (uint16_t)(int)(snr_est * 10.0f + 1000.0f)));

        rx_metrics_update(metrics, sync, snr_est, rx_status, nbytes_out > 0);

        if (nbytes_out > 0)
        {
            /* A decoded control frame proves the audio just consumed was a
             * DATAC16 burst, not payload.  The payload decoder was fed the
             * same audio and may have trial-synced on it (its correlator can
             * latch a control preamble), and a stale sync makes it decode the
             * NEXT real payload burst with the wrong timing/frequency
             * estimate.  Ask it to drop that sync -- see rx_worker_thread.
             * Monitor decoders are their own instances and must not nudge the
             * live payload plane's sync. */
            if (state->mode == FREEDV_MODE_DATAC16 && main_path)
                atomic_store(&g_payload_resync_req, true);

            /* The audio captured after the frame's last sample and not yet
             * decoded: how long ago it ended (the carousel answers a frame
             * only within its mode's decode bound, docs/CAROUSEL-TURNS.md R4). */
            long behind = (long)state->backlog + state->demod_count + (sample_count - fed);
            uint32_t age_ms = behind > 0 ? (uint32_t)(behind * 1000L / FREEDV_FS_8000) : 0;
            HLOGD("modem-rx", "Decoded frame mode=%d (%s) bytes=%zu snr=%.2f age=%u ms%s",
                  fmode,
                  mode_name_from_enum(fmode),
                  nbytes_out,
                  snr_est, age_ms, state->branch ? " (extra receiver)" : "");
            /* Receive diversity: the first receiver to decode a frame
             * delivers it; the other's copy is dropped (rx_diversity.h).  An
             * extra receiver's frame is older than its own decoder says, by
             * that receiver's delay behind the main radio. */
            if (!monitor && atomic_load(&g_div_active))
            {
                uint64_t end_ms = monotonic_ms() - age_ms;
                bool own = false, again = false, timed = true;
                uint32_t div_age = age_ms;
                const char *why = NULL;
                if (state->branch)
                    timed = div_frame_age(state->branch, fmode, age_ms, &div_age, &why);
                if (!rxdiv_admit_ex(state->branch, state->bytes_out, nbytes_out, fmode, end_ms,
                                    timed, &own, &again))
                {
                    if (own)
                    {
                        HLOGD("modem-rx", "%s: our own frame, heard back by the extra receiver: dropped",
                              mode_name_from_enum(fmode));
                        goto next_step;
                    }
                    if (again)
                        HLOGD("modem-rx", "%s: the main radio decoded it too, after the extra "
                              "receiver: dropped (answered from the extra receiver's copy)",
                              mode_name_from_enum(fmode));
                    else
                        HLOGD("modem-rx", "%s: duplicate of a frame the %s receiver delivered",
                              mode_name_from_enum(fmode), state->branch ? "main" : "extra");
                    /* A frame both decoded measured the extra receiver's
                     * delay: say so the first time, and when it moves. */
                    int32_t d = rxdiv_branch_delay_signed_ms(1);
                    int32_t was = atomic_load(&g_div_logged_delay);
                    if (rxdiv_branch_delay_measured(1) &&
                        (was == INT32_MIN || (d > was ? d - was : was - d) >= 100) &&
                        atomic_compare_exchange_strong(&g_div_logged_delay, &was, d))
                        HLOGI("modem-rx", "extra receiver: %d ms %s the main radio "
                              "(measured on frames both decoded)",
                              d < 0 ? -d : d, d < 0 ? "ahead of" : "behind");
                    /* The delay fell below the estimate its frames were timed
                     * from: until now that estimate was early (rx_diversity.h). */
                    int32_t dd, dlo;
                    if (rxdiv_take_delay_drop(1, &dd, &dlo))
                        HLOGW("modem-rx", "extra receiver: delay fell to %d ms, more than %d ms "
                              "under the lowest before it (%d ms); a frame answered from it "
                              "just before may have been timed early (the estimate now follows)",
                              dd, DIV_ANCHOR_MARGIN_MS, dlo);
                    goto next_step;
                }
                if (again)
                    HLOGD("modem-rx", "%s: the main radio decoded it too, after the extra "
                          "receiver: answered from the main radio's copy",
                          mode_name_from_enum(fmode));
                else if (state->branch && timed)
                {
                    atomic_fetch_add(&g_div_first_answered, 1);
                    HLOGD("modem-rx", "%s frame from the extra receiver first, snr=%.1f: "
                          "answered", mode_name_from_enum(fmode), snr_est);
                }
                else if (state->branch)
                {
                    atomic_fetch_add(&g_div_first_data, 1);
                    HLOGD("modem-rx", "%s frame from the extra receiver first, snr=%.1f: "
                          "data only, not answered (%s)", mode_name_from_enum(fmode), snr_est, why);
                }
                if (state->branch)
                    age_ms = div_age;
            }
            if (monitor)
                process_monitor_frame(state->bytes_out, nbytes_out,
                                      fmode, snr_est);
            else
                process_received_frame(state->bytes_out,
                                       nbytes_out,
                                       state->bytes_cap,
                                       arq_policy_ready,
                                       snr_est,
                                       fmode,
                                       seeded,
                                       state->listener_seed,
                                       age_ms,
                                       fade_db);
        }
next_step:

        /* Whole chunk fed and freedv produced nothing and wants no input
         * (nin==0): its internal buffer is drained — done with this chunk. */
        if (fed >= sample_count && nin == 0 && nbytes_out == 0)
            break;
    }

    if (guard >= 256)
    {
        HLOGW("modem-rx",
              "rx_decoder_consume_chunk guard limit reached (mode=%d, demod_count=%d)",
              state->mode,
              state->demod_count);
    }
}


// Threads


// Function to handle TX logic for the broadcast tx path
void *tx_thread(void *g_modem)
{
    generic_modem_t *modem = (generic_modem_t *)g_modem;
    uint8_t *data = NULL;
    size_t data_size = 0;
    uint64_t beacon_wait_since = 0;   /* when a station message began waiting on a busy channel */

    while (!mercury_stop)
    {
        arq_runtime_snapshot_t arq_snapshot;
        memset(&arq_snapshot, 0, sizeof(arq_snapshot));
        bool have_arq_snapshot = arq_get_runtime_snapshot(&arq_snapshot);
        bool arq_policy_ready = arq_mode_policy_ready_snapshot(have_arq_snapshot, &arq_snapshot);

        size_t pending_arq_data = size_buffer(data_tx_buffer_arq);
        size_t pending_arq_control = size_buffer(data_tx_buffer_arq_control);
        size_t pending_broadcast = size_buffer(data_tx_buffer_broadcast);
        /* Application bytes only become frames inside a connected session.
         * Outside one they are waiting for a CONNECT that may never come --
         * e.g. a client's late write after the peer hung up -- and must not
         * count as ARQ traffic: that pinned the modem to the ARQ control mode,
         * so broadcast frames (sent only at the listen mode's frame size)
         * never went out again and the broadcast port stopped being read.
         * Seen on air: a 352-frame carousel stalled for 80 minutes after 12
         * frames.  The frames ARQ does build outside a session (CALL, ACCEPT,
         * teardown) are in the control queue and still count below.
         *
         * "Connected" deliberately excludes DISCONNECTING too: a disconnect
         * with bytes still queued is deferred while CONNECTED until they
         * drain, and DISCONNECTING itself only sends DISCONNECT control
         * frames, so leftover app bytes there are never framed either. */
        int pending_arq_app = (have_arq_snapshot && arq_snapshot.connected)
                              ? arq_snapshot.tx_backlog_bytes : 0;
        bool arq_tx_queued =
            (pending_arq_app > 0) ||
            (pending_arq_data > 0) ||
            (pending_arq_control > 0);
        /* A station message waits out a session or a carousel, without
         * counting as traffic meanwhile: the session's actions are waited for
         * as usual. */
        gw_beacon_tick(have_arq_snapshot ? &arq_snapshot : NULL, arq_tx_queued);
        int beacon_mode = beacon_next_mode();
        bool beacon_ready = beacon_mode >= 0 && !arq_tx_queued &&
                            !arq_session_active() && !bcast_carousel_sending();
        /* Application backlog includes bytes in flight, not work this
         * thread can send. Wait on the action queue so the FSM can wake
         * us with its next keydown instead of polling after 100 ms. */
        bool local_tx_queued =
            (pending_arq_data > 0) ||
            (pending_arq_control > 0) ||
            (pending_broadcast > 0) ||
            beacon_ready;
        if (arq_policy_ready && arq_snapshot.trx != TX && arq_tx_queued)
        {
            int desired_mode = arq_snapshot.preferred_tx_mode;
            if (desired_mode >= 0)
                maybe_switch_modem_mode(modem, desired_mode, arq_snapshot.trx, false);
        }
        else if (arq_snapshot.trx != TX && beacon_ready)
        {
            maybe_switch_modem_mode(modem, beacon_mode, arq_snapshot.trx, false);
        }
        else if (arq_snapshot.trx != TX &&
                 !arq_tx_queued &&
                 pending_broadcast > 0)
        {
            /* Keep pure broadcast TX on the listen mode's payload mode/frame
             * size.  Read live rather than latched once at thread start, so a
             * MODE command actually moves broadcast TX; otherwise the frame
             * size would follow the new mode while TX stayed on the old one
             * and the size gate below would silently drop every frame. */
            int listen = atomic_load(&modem_listen_mode);
            if (listen >= 0)
                maybe_switch_modem_mode(modem, listen, arq_snapshot.trx, false);
        }

        size_t payload_bytes_per_modem_frame = 0;
        int frames_per_burst = 1;
        int tx_frames_per_burst = 1;
        pthread_mutex_lock(&modem_pool_lock);
        int tx_mode = modem->mode;
        payload_bytes_per_modem_frame = modem->payload_bytes_per_modem_frame;
        if (modem_codec_valid(&modem->codec))
            frames_per_burst = modem->codec.be->frames_per_burst(modem->codec.ctx);
        pthread_mutex_unlock(&modem_pool_lock);

        if (payload_bytes_per_modem_frame != 14)
            tx_frames_per_burst = frames_per_burst;

        size_t required = payload_bytes_per_modem_frame * (size_t)tx_frames_per_burst;
        if (required == 0)
        {
            usleep(100000);
            continue;
        }

        if (data_size != required)
        {
            uint8_t *new_data = (uint8_t *)realloc(data, required);
            if (!new_data)
            {
                HLOGE("modem-tx", "Failed to allocate memory for TX data.");
                usleep(100000);
                continue;
            }
            data = new_data;
            data_size = required;
        }

        bool sent_from_action = false;
        bool waited_for_action = false;
        arq_action_t action = {0};
        bool have_action = arq_try_dequeue_action(&action);
        if (!have_action && !local_tx_queued)
        {
            waited_for_action = true;
            have_action = arq_wait_dequeue_action(&action, ARQ_ACTION_WAIT_MS);
        }
        /* After the wait, not before it: a DISCONNECT queued behind an ABORT
         * that came during the wait is taken at the ABORT's count. */
        tx_note_taken(have_action ? &action : NULL);

        if (have_action && action.type == ARQ_ACTION_TX_PATTERN)
        {
            /* Pattern ACK: a self-contained MFSK tone burst.  Emit it directly
             * without touching the codec/mode (it is not a coded frame). */
            if (send_pattern_ack(action.pattern_kind) == 0)
                sent_from_action = true;
            else
            {
                /* As for a keydown: the carousel waits for the pattern to
                 * end before it arms anything, so tell it it has. */
                HLOGW("modem-tx", "Failed to send pattern ACK");
                arq_modem_ptt_off();
            }
        }
        else if (have_action)
        {
            int a_frames = 0;
            if (action.type == ARQ_ACTION_MODE_SWITCH)
            {
                if (action.mode >= 0)
                    maybe_switch_modem_mode(modem, action.mode, RX, true);
                sent_from_action = true;
            }
            else if (action.type == ARQ_ACTION_TX_KEYDOWN)
            {
                if (send_modulated_keydown(modem, action.keydown) != 0)
                {
                    /* Nothing went out, but the carousel waits for its keydown
                     * to end before it arms anything: tell it it has. */
                    HLOGW("modem-tx", "Failed to send keydown of %d bursts",
                          action.keydown ? action.keydown->n : 0);
                    arq_modem_ptt_off();
                }
                free(action.keydown);
                sent_from_action = true;
            }
            else if (read_action_frames(modem, &action, &data, &data_size,
                                        &a_frames) == 0)
            {
                /* The ARQ's own station ID (#754): it waits for the end of its
                 * keydown, to place a call held behind it. */
                bool station_id = action.type == ARQ_ACTION_TX_CONTROL && a_frames == 1 &&
                                  frame_header_packet_type(data[0]) == PACKET_TYPE_STATION &&
                                  frame_header_extension(data[0]) == STATION_ID_LAYOUT;
                int rc = send_modulated_data_with_cq_status(modem, data, a_frames);
                if (rc == 0)
                    sent_from_action = true;
                else
                    HLOGW("modem-tx", "Failed to send queued TX action");
                if (station_id)
                    arq_notify_station_id_sent(rc == 0);
            }
        }

        /* The action may have changed the mode, and the sizes above are the old
         * one's: what follows would key a frame cut to the wrong size, or read
         * past the end of data.  Start over with the sizes of the mode now on. */
        if (have_action)
        {
            beacon_wait_since = 0;
            continue;
        }

        cbuf_handle_t arq_tx_buffer = (payload_bytes_per_modem_frame == 14) ? data_tx_buffer_arq_control : data_tx_buffer_arq;
        if (!sent_from_action && size_buffer(arq_tx_buffer) >= required)
        {
            /* The ring write can precede its action. A 14-byte frame
             * alone never authorizes PSKC: it may be a DATAC16 retry
             * following a short DISCONNECT. Re-read sizes after switching. */
            if (tx_mode == MERCURY_MODE_PSKC)
            {
                if (maybe_switch_modem_mode(modem, ARQ_CONTROL_MODE, RX, true) < 0)
                    usleep(100000);
                continue;
            }
            for (int i = 0; i < tx_frames_per_burst; i++)
            {
                read_buffer(arq_tx_buffer, data + (payload_bytes_per_modem_frame * i), payload_bytes_per_modem_frame);
            }
            if (send_modulated_data_with_cq_status(modem, data, tx_frames_per_burst) < 0)
                HLOGW("modem-tx", "Failed to send ARQ buffered frame");
        }

        /* A station message, once the modem is on its mode.  It keys when no
         * decoder is on a frame, or after ~10 s of waiting regardless, as a
         * DISCONNECT does (ARQ_CHANNEL_DEFER_MAX): a decoder stuck in false
         * sync must not hold it for good. */
        if (!sent_from_action && beacon_ready && tx_mode == beacon_mode)
        {
            uint64_t now = virtual_clock_enabled() ? time_now_ms() : monotonic_ms();
            bool heard = arq_channel_heard();
            if (!heard || (beacon_wait_since != 0 &&
                           now - beacon_wait_since >=
                               (uint64_t)ARQ_CHANNEL_DEFER_MS * ARQ_CHANNEL_DEFER_MAX))
            {
                beacon_t b;
                beacon_wait_since = 0;
                /* A host's message goes after ~10 s of a busy channel; the
                 * gateway beacon is unattended, so it is dropped instead and
                 * waits for its next turn. */
                if (heard && beacon_next_is_gateway())
                {
                    if (beacon_take(&b))
                        HLOGI("modem-tx", "Gateway beacon dropped: the channel stayed busy");
                }
                else if (beacon_take(&b) && b.len == payload_bytes_per_modem_frame && b.len <= data_size)
                {
                    memcpy(data, b.frame, b.len);
                    HLOGI("modem-tx", "Sending station message on %s%s",
                          mode_name_from_enum(b.mode), heard ? " (the channel stayed busy)" : "");
                    if (send_modulated_data_with_cq_status(modem, data, 1) < 0)
                        HLOGW("modem-tx", "Failed to send station message");
                    /* One beacon per station: a host that sends station
                     * frames (radiod's position beacon) holds ours; a
                     * station ID (layout 3) does not. */
                    else if (gw_beacon_frame_holds(b.frame[0]) &&
                             gw_beacon_host_sent(now) && gw_beacon_enabled())
                        HLOGI("modem-tx", "A host sends station beacons: gateway beacon held "
                                          "(until %d h after its last one)",
                              GW_BEACON_HOST_HOLD_S / 3600);
                }
                else
                    HLOGW("modem-tx", "Station message dropped: it no longer fits the %s frame",
                          mode_name_from_enum(tx_mode));
                sent_from_action = true;
            }
            else if (beacon_wait_since == 0)
                beacon_wait_since = now;
        }
        else
            beacon_wait_since = 0;

        size_t expect_bcast = atomic_load(&broadcast_frame_size);
        if (!beacon_ready &&
            size_buffer(data_tx_buffer_broadcast) >= required &&
            expect_bcast > 0 &&
            payload_bytes_per_modem_frame == expect_bcast)
        {
            for (int i = 0; i < tx_frames_per_burst; i++)
            {
                read_buffer(data_tx_buffer_broadcast, data + (payload_bytes_per_modem_frame * i), payload_bytes_per_modem_frame);
            }
            if (send_modulated_data_with_cq_status(modem, data, tx_frames_per_burst) < 0)
                HLOGW("modem-tx", "Failed to send broadcast buffered frame");
        }

        /* A station message waiting (on a busy channel, or for its mode) sleeps
         * too: the broadcast ring is held behind it, so a full ring would
         * otherwise spin this loop until the beacon goes. */
        if (!sent_from_action && !waited_for_action &&
            (beacon_ready ||
             (size_buffer(data_tx_buffer_arq) < required &&
              size_buffer(data_tx_buffer_arq_control) < required &&
              size_buffer(data_tx_buffer_broadcast) < required)))
        {
            usleep(100000); // sleep for 100ms if there is no data to send
        }
    }

    free(data);
    return NULL;
}

// Function to handle RX logic for the broadcast rx path

/* --- Monitor mode: per-mode passive decoders ------------------------------
 *
 * While monitor is on, one rx_worker_t per mode (monitor_modes[]) decodes the
 * same audio as the control/payload planes but with its own codec instance, so
 * it never contends with or disturbs the live planes.  Each decoded frame is
 * reported by process_monitor_frame(); nothing feeds the ARQ FSM. */

/* Open a fresh instance for every monitor mode and start its worker.  Returns
 * how many workers were started.  A mode that fails to open is skipped -- the
 * rest still monitor. */
static int monitor_workers_start(rx_worker_t *mws, int max)
{
    int ring_bytes = rx_burst_capacity_samples() * (int)sizeof(int16_t);
    int n = 0;

    for (size_t i = 0; i < MONITOR_MODE_COUNT && n < max; i++)
    {
        int mode = monitor_modes[i];
        const modem_backend_t *be = backend_for_mode(mode);
        void *ctx = be ? be->open(mode) : NULL;
        if (!ctx)
        {
            HLOGW("modem-rx", "monitor: could not open %s",
                  mode_name_from_enum(mode));
            continue;
        }
        if (be->configure)
            be->configure(ctx, 1, 0);
        /* Plain decode only: no cross-frame HARQ combining (a monitor watches
         * unrelated frames of the same mode) and no session CRC seed. */
        if (be->set_harq)
            be->set_harq(ctx, 0);
        if (be->set_crc_seed)
            be->set_crc_seed(ctx, 0, 1);

        rx_worker_t *w = &mws[n];
        memset(w, 0, sizeof(*w));
        pthread_mutex_init(&w->mlock, NULL);
        w->ring = circular_buf_init((uint8_t *)malloc((size_t)ring_bytes),
                                    ring_bytes);
        if (!w->ring)
        {
            be->close(ctx);
            pthread_mutex_destroy(&w->mlock);
            continue;
        }
        w->own_codec.be  = be;
        w->own_codec.ctx = ctx;
        modem_own_inst_register(ctx);
        w->monitor = true;
        atomic_store(&w->mode, mode);
        atomic_store(&w->policy_ready, false);
        atomic_store(&w->running, true);
        if (pthread_create(&w->tid, NULL, rx_worker_thread, w) != 0)
        {
            atomic_store(&w->running, false);
            modem_own_inst_release(ctx);
            be->close(ctx);
            free(w->ring->buffer);
            circular_buf_free(w->ring);
            pthread_mutex_destroy(&w->mlock);
            continue;
        }
        n++;
    }
    return n;
}

/* Stop and release the monitor workers (join before freeing what they touch). */
static void monitor_workers_stop(rx_worker_t *mws, int n)
{
    for (int i = 0; i < n; i++)
    {
        rx_worker_t *w = &mws[i];
        atomic_store(&w->running, false);
        pthread_join(w->tid, NULL);
        rx_decoder_dispose(&w->state);
        if (modem_codec_valid(&w->own_codec))
        {
            modem_own_inst_release(w->own_codec.ctx);
            w->own_codec.be->close(w->own_codec.ctx);
        }
        if (w->ring)
        {
            free(w->ring->buffer);
            circular_buf_free(w->ring);
        }
        pthread_mutex_destroy(&w->mlock);
    }
}

/* --- Receive diversity: the extra receiver's planes ----------------------
 *
 * One worker per main plane (control, payload, and the two MFSK call
 * listeners), fed the extra receiver's audio and set to whatever mode its
 * main counterpart is on, so the extra receiver hears exactly what the main
 * radio is listening for.  Twice the main path's decode work, no more.
 * docs/RX-DIVERSITY.md. */
enum { DIV_CTRL, DIV_PAY, DIV_LISTEN, DIV_LISTEN_ALT, DIV_PLANES };

/* How long after our own transmission ends the extra receiver's audio is
 * still ignored, beyond its delay: it hears our TX at full strength, and a
 * frame of ours decoded there would reach our own ARQ as the peer's. */
#define DIV_TX_GUARD_MS 500
#define DIV_READ_MAX      8000     /* samples taken from the input per read  */
#define DIV_STREAM_LOST_MS 5000    /* no packet this long: say the stream stopped */
#define DIV_REPORT_MS     600000   /* how it is doing, every ten minutes      */

static int div_workers_start(rx_worker_t *ws, div_pool_t *pools)
{
    int ring_bytes = rx_burst_capacity_samples() * (int)sizeof(int16_t);
    for (int i = 0; i < DIV_PLANES; i++)
    {
        rx_worker_t *w = &ws[i];
        memset(w, 0, sizeof(*w));
        memset(&pools[i], 0, sizeof(pools[i]));
        pthread_mutex_init(&pools[i].lock, NULL);
        pthread_mutex_init(&w->mlock, NULL);
        uint8_t *mem = (uint8_t *)malloc((size_t)ring_bytes);
        w->ring = mem ? circular_buf_init(mem, ring_bytes) : NULL;
        w->div = &pools[i];
        w->state.branch = 1;
        w->state.own_lock = &pools[i].lock;
        pools[i].listener = i == DIV_LISTEN || i == DIV_LISTEN_ALT;
        pools[i].seed_gen = atomic_load(&g_crc_seed_gen) - 1;   /* apply on first use */
        atomic_store(&w->mode, i == DIV_CTRL ? ARQ_CONTROL_MODE
                             : i == DIV_PAY ? FREEDV_MODE_DATAC15
                             : i == DIV_LISTEN ? MERCURY_MODE_MFSK : MERCURY_MODE_MFSK_N32);
        atomic_store(&w->running, w->ring != NULL);
        if (!w->ring || pthread_create(&w->tid, NULL, rx_worker_thread, w) != 0)
        {
            atomic_store(&w->running, false);
            if (w->ring)
            {
                free(w->ring->buffer);
                circular_buf_free(w->ring);
            }
            else
                free(mem);
            pthread_mutex_destroy(&w->mlock);
            pthread_mutex_destroy(&pools[i].lock);
            HLOGE("modem-rx", "extra receiver: could not start its decoders");
            return i;
        }
    }
    return DIV_PLANES;
}

static void div_workers_stop(rx_worker_t *ws, div_pool_t *pools, int n)
{
    for (int i = 0; i < n; i++)
    {
        rx_worker_t *w = &ws[i];
        atomic_store(&w->running, false);
        pthread_join(w->tid, NULL);
        rx_decoder_dispose(&w->state);
        div_pool_close(&pools[i]);
        if (w->ring)
        {
            free(w->ring->buffer);
            circular_buf_free(w->ring);
        }
        pthread_mutex_destroy(&w->mlock);
        pthread_mutex_destroy(&pools[i].lock);
    }
}

static void div_workers_flush(rx_worker_t *ws, int n, bool unsync)
{
    for (int i = 0; i < n; i++)
    {
        if (unsync)
            atomic_store(&ws[i].unsync_req, true);
        atomic_store(&ws[i].flush_req, true);
    }
}

void *rx_thread(void *g_modem)
{
    generic_modem_t *modem = (generic_modem_t *)g_modem;
    int32_t *capture_i32 = NULL;
    int16_t *capture_i16 = NULL;
    /* What the decoders get: the notched copy when the notch is on, else
     * capture_i16 itself.  capture_i16 stays as captured for the channel-busy
     * detector and the waterfall, which must keep seeing carriers. */
    int16_t *notched_i16 = NULL;
    int16_t *blanked_i16 = NULL;   /* the blanker's copy, when on */
    int capture_cap = 0;
    /* One worker per plane.  rx_thread keeps ownership of reading
     * capture_buffer, the flush policy and the spectrum/busy work; the workers
     * only decode. */
    static rx_worker_t w_ctrl, w_pay, w_listen, w_listen_alt;
    /* ...and the short connect frames' listeners:
     * [0] at the geometry of the floor w_listen decodes, [1] at the other. */
    static rx_worker_t w_sc[2];
    bool ctrl_was_sync = false, pay_was_sync = false;   /* for preamble edges (arq_note_rx_preamble) */
    /* Pattern-ACK window, and whether an ACK was due on the previous chunk
     * (its rising edge resets the window; see the detector below). */
    mfsk_pattern_window_t pat_win = {0};
    bool pat_armed = false;
    bool ack_was_due = false;
    long long ack_due_from = 0;   /* window samples when the current ACK became due */
    memset(&w_ctrl, 0, sizeof(w_ctrl));
    memset(&w_pay,  0, sizeof(w_pay));
    memset(&w_listen, 0, sizeof(w_listen));
    memset(&w_listen_alt, 0, sizeof(w_listen_alt));
    memset(w_sc, 0, sizeof(w_sc));
    pthread_mutex_init(&w_ctrl.mlock, NULL);
    pthread_mutex_init(&w_pay.mlock,  NULL);
    pthread_mutex_init(&w_listen.mlock, NULL);
    pthread_mutex_init(&w_listen_alt.mlock, NULL);
    for (int k = 0; k < 2; k++)
        pthread_mutex_init(&w_sc[k].mlock, NULL);
    w_pay.takes_payload_resync = true;
    rx_pair_t pair = {0};
    w_ctrl.state.pair = w_pay.state.pair = &pair;
    /* Two seconds of 8 kHz int16 per plane: the same order as the capture
     * backlog cap, so a stalled worker is bounded by its own ring rather than
     * by starving the other plane. */
    int ring_bytes = rx_burst_capacity_samples() * (int)sizeof(int16_t);
    w_ctrl.ring = circular_buf_init((uint8_t *)malloc(ring_bytes), ring_bytes);
    w_pay.ring  = circular_buf_init((uint8_t *)malloc(ring_bytes), ring_bytes);
    w_listen.ring = circular_buf_init((uint8_t *)malloc(ring_bytes), ring_bytes);
    w_listen_alt.ring = circular_buf_init((uint8_t *)malloc(ring_bytes), ring_bytes);
    for (int k = 0; k < 2; k++)
        w_sc[k].ring = circular_buf_init((uint8_t *)malloc(ring_bytes), ring_bytes);
    if (!w_ctrl.ring || !w_pay.ring || !w_listen.ring || !w_listen_alt.ring ||
        !w_sc[0].ring || !w_sc[1].ring)
    {
        HLOGE("modem-rx", "could not allocate decoder rings; RX disabled");
        return NULL;
    }
    /* The carrier notch, this thread's own.  Off, rx_notch_new() allocates
     * nothing and returns NULL, and the notch is never called. */
    bool notch_wanted = rx_notch_setting();
    rx_notch_t *notch = rx_notch_new(notch_wanted, 8000);
    uint64_t notch_engaged_seen = 0, notch_released_seen = 0;
    if (notch)
        HLOGI("modem-rx", "carrier notch on");
    else if (notch_wanted)
        HLOGE("modem-rx", "carrier notch: cannot allocate its state, running without it");
    /* The impulse blanker, likewise; it works in place, on its own copy of
     * the decoders' audio (blanked_i16), so capture_i16 stays raw. */
    bool blanker_wanted = rx_blanker_setting();
    rx_blanker_t *blanker = rx_blanker_new(blanker_wanted);
    uint64_t blanker_logged_at = 0;
    if (blanker)
        HLOGI("modem-rx", "impulse blanker on (the decoders hear the audio %d ms late)",
              RX_BLANKER_DELAY / 8);
    else if (blanker_wanted)
        HLOGE("modem-rx", "impulse blanker: cannot allocate its state, running without it");
    atomic_store(&w_ctrl.mode, ARQ_CONTROL_MODE);
    atomic_store(&w_pay.mode,  FREEDV_MODE_DATAC15);
    atomic_store(&w_ctrl.running, true);
    atomic_store(&w_pay.running,  true);
    pthread_create(&w_ctrl.tid, NULL, rx_worker_thread, &w_ctrl);
    pthread_create(&w_pay.tid,  NULL, rx_worker_thread, &w_pay);

    /* Third and fourth workers: MFSK, fed only while LISTENING with the
     * payload plane on another mode.  A caller escalates to the MFSK floor
     * after its fast DATAC16 CALLs (ARQ_CALL_FAST_SLOTS); without these a
     * station that was only listening could not decode those CALLs at all --
     * its payload decoder sits on the listen (-m) mode and its control decoder
     * on DATAC16.  They cost two more decoders while listening; during a
     * session they are not fed, but each still takes ~0.6 % of a Pi 4 core
     * (as the one listener did alone).
     *
     * One decodes the floor of the station's own bandwidth (the 500 Hz one at
     * BW500), the other the other floor: a caller escalates to the floor of
     * ITS bandwidth, which need not be ours.  With only our own, a BW500
     * listener never heard a BW2750 caller's MFSK CALLs, nor a BW2300 one a
     * BW500 caller's (#442: K7EK at 2750 calling KG9NI at 500, four MFSK
     * CALLs unheard; the session was found on a DATAC16 one).  The callee
     * answers on the CALL's own carrier (accept_carrier), which the caller
     * listens on, and the session then runs at the lower bandwidth.  Each
     * worker has both instances open; its mode picks the one it feeds. */
    rx_worker_t *listeners[4] = { &w_listen, &w_listen_alt, &w_sc[0], &w_sc[1] };
    /* The short frames' two only with arq:short_connect on. */
    int nlisten = atomic_load(&arq_short_connect) ? 4 : 2;
    for (int l = 0; l < nlisten; l++)
    {
        rx_worker_t *w = listeners[l];
        bool sc = l >= 2;   /* a short connect frames' listener */
        const modem_backend_t *be = backend_for_mode(MERCURY_MODE_MFSK);
        void *ctx = be ? be->open(sc ? MERCURY_MODE_MFSK_SC : MERCURY_MODE_MFSK) : NULL;
        void *nctx = ctx ? be->open(sc ? MERCURY_MODE_MFSK_N32_SC : MERCURY_MODE_MFSK_N32) : NULL;
        if (nctx)
        {
            if (be->configure)
                be->configure(nctx, 1, 0);
            w->own_narrow.be  = be;
            w->own_narrow.ctx = nctx;
            modem_own_inst_register(nctx);
        }
        if (ctx)
        {
            if (be->configure)
                be->configure(ctx, 1, 0);
            w->own_codec.be  = be;
            w->own_codec.ctx = ctx;
            modem_own_inst_register(ctx);
            atomic_store(&w->mode, l == 0 ? MERCURY_MODE_MFSK : l == 1 ? MERCURY_MODE_MFSK_N32
                                 : l == 2 ? MERCURY_MODE_MFSK_SC : MERCURY_MODE_MFSK_N32_SC);
            atomic_store(&w->running, true);
            pthread_create(&w->tid, NULL, rx_worker_thread, w);
        }
        else
            HLOGW("modem-rx", "could not open the MFSK call listener (%s floor%s); "
                  "MFSK CALLs on it will be heard only during a session",
                  l % 2 == 0 ? "own" : "other", sc ? ", short frames" : "");
    }
    /* Receive diversity: the extra receiver's input and its planes. */
    rx_worker_t div_workers[DIV_PLANES];
    div_pool_t  div_pools[DIV_PLANES];
    int div_count = 0;
    int16_t *div_buf = NULL;
    uint64_t div_guard_until = 0;     /* its audio is ignored until then (our TX) */
    uint64_t div_report_at = 0;
    bool div_stream_up = false, div_listen_fed = false, div_listen_alt_fed = false;
    if (g_div_enabled)
    {
        rxdiv_reset(g_div_delay_ms);
        atomic_store(&g_div_logged_delay, INT32_MIN);
        atomic_store(&g_div_first_answered, 0);
        atomic_store(&g_div_first_data, 0);
        div_buf = (int16_t *)malloc(sizeof(int16_t) * DIV_READ_MAX);
        if (div_buf && rx_extra_start(&g_div_input) == 0)
        {
            div_count = div_workers_start(div_workers, div_pools);
            if (div_count == DIV_PLANES)
            {
                atomic_store(&g_div_active, true);
                div_report_at = monotonic_ms() + DIV_REPORT_MS;
                HLOGI("modem-rx", "receive diversity ON: decoding the extra receiver alongside "
                      "the main radio (assumed delay %u ms until measured)", g_div_delay_ms);
            }
            else
            {
                div_workers_stop(div_workers, div_pools, div_count);
                div_count = 0;
                rx_extra_stop();
            }
        }
        if (!div_count)
            HLOGE("modem-rx", "receive diversity could not start; receiving on the main radio only");
    }
    bool listen_fed = false, listen_alt_fed = false;
    bool sc_fed[2] = { false, false };
    uint32_t listen_spells_seen = 0;
    uint32_t listen_releases_seen = 0;
    bool listen_spells_known = false;
    /* Monitor mode: per-mode passive decoders, started on the MONITOR-ON
     * transition and stopped on OFF. */
    rx_worker_t monitor_workers[MONITOR_MODE_COUNT];
    int monitor_count = 0;
    bool monitor_active = false;
    int last_pref_rx_mode = -1;
    int last_pref_tx_mode = -1;
    bool was_tx = false;
    uint64_t spectrum_next_ms = 0; /* throttle FFT to ~20 fps */
    /* No occupancy verdicts until the spectrum's FFT window holds only real
     * audio: at start-up (it starts zeroed) and after each of our own overs,
     * whose capture is digital silence that reaches us ~50 ms late through the
     * radio's audio path.  Measured on a hermes-radio-daemon sBitx: exact
     * zeros from PTT ON + 40 ms to PTT OFF + ~50 ms. */
    uint64_t busy_holdoff_until_ms = monotonic_ms() + BUSY_TX_HOLDOFF_MS;
    bool busy_was_on = false;   /* g_busy_enabled at the last chunk */
    bool spectrum_first_log = true;

    /* --- RX thread rate diagnostics (prints every ~5 seconds) --- */
    uint64_t rx_diag_start_ms = monotonic_ms();
    uint64_t rx_diag_total_samples = 0;
    uint32_t rx_diag_iterations = 0;
    uint64_t rx_diag_read_time_ms = 0; /* cumulative time blocked in read_buffer */

    while (!mercury_stop)
    {
        arq_runtime_snapshot_t arq_snapshot;
        memset(&arq_snapshot, 0, sizeof(arq_snapshot));
        bool have_arq_snapshot = arq_get_runtime_snapshot(&arq_snapshot);
        bool arq_policy_ready = arq_mode_policy_ready_snapshot(have_arq_snapshot, &arq_snapshot);
        int payload_mode = select_payload_rx_mode(&arq_snapshot, arq_policy_ready);
        int pref_rx_mode = -1;
        int pref_tx_mode = -1;
        if (arq_policy_ready)
        {
            pref_rx_mode = arq_snapshot.preferred_rx_mode;
            pref_tx_mode = arq_snapshot.preferred_tx_mode;
            if (pref_rx_mode != last_pref_rx_mode || pref_tx_mode != last_pref_tx_mode)
            {
                HLOGD("modem-rx", "ARQ preferred modes: rx=%d tx=%d", pref_rx_mode, pref_tx_mode);
                last_pref_rx_mode = pref_rx_mode;
                last_pref_tx_mode = pref_tx_mode;
            }

        }

        if (arq_policy_ready && arq_snapshot.trx == TX)
        {
            // Half-duplex local TX: drain capture at low cost and skip demod work.
            drain_capture_buffer_fast(RX_TX_DRAIN_SAMPLES);
            if (div_count)
                rx_extra_discard();   /* the extra receiver hears our own TX */
            was_tx = true;
            continue;
        }

        /* PTT just dropped: flush the capture buffer to discard audio that
         * accumulated during TX (drain rate < input rate → backlog builds up).
         * Without this flush, the decoders chew through stale TX-era samples
         * and miss the start of the peer's ACK/reply frame.
         * Also reset the decoder sample accumulators (demod_count=0) so that
         * pre-TX samples queued in demod_in are not mixed with post-TX audio.
         *
         * We intentionally do NOT call freedv_set_sync(UNSYNC) here.
         * The OFDM state machine already transitions to "search" mode after
         * completing or failing a packet (UW_BAD / packet_count == np).
         * Calling UNSYNC zeros the entire rxbuf, which starves the preamble
         * correlation normalizer (mag2 ≈ 0 in est_timing_and_freq) and causes
         * ~50% first-attempt decode failures when the peer's signal arrives
         * before the rxbuf refills with enough real audio (~770ms).
         * With rxbuf left intact (containing harmless old decoded audio or
         * noise floor), the normalizer stays well-conditioned and preamble
         * detection works immediately on real post-TX audio. */
        if (was_tx)
        {
            /* Under a virtual clock, the peer's reply can already be in the
             * capture ring by the time this thread notices the TX->RX edge
             * (the sim keeps stepping signal time while this wall-scheduled
             * thread waits its turn), so flushing the ring here destroys the
             * head of the reply -- observed as a data phase stuck retrying at
             * control rate.  The TX-era backlog the flush exists for cannot
             * build up there anyway: the drain path consumed it during TX and
             * the sock transport backpressures the sim.  Keep the decoder
             * accumulator resets (they only drop pre-TX partial input). */
            if (!virtual_clock_enabled())
                clear_buffer(capture_buffer);
            rx_pair_flush(&pair);
            /* The workers own their demod accumulators, so ask them to drop
             * what they hold rather than reaching into their state. */
            atomic_store(&w_ctrl.flush_req, true);
            atomic_store(&w_pay.flush_req, true);
            busy_holdoff_until_ms = monotonic_ms() + BUSY_TX_HOLDOFF_MS;
            atomic_store(&w_listen.flush_req, true);
            atomic_store(&w_listen_alt.flush_req, true);
            atomic_store(&w_sc[0].flush_req, true);
            atomic_store(&w_sc[1].flush_req, true);
            for (int t = 0; t < monitor_count; t++)
                atomic_store(&monitor_workers[t].flush_req, true);
            /* the pattern ring holds audio from before the keydown */
            mfsk_pattern_window_reset(&pat_win);
            /* so does the blanker's delay line (25 ms), which feeds the
             * decoders and the pattern window */
            rx_blanker_flush(blanker);
            ack_due_from = 0;
            /* The extra receiver is still hearing our TX for its delay. */
            if (div_count)
            {
                rx_extra_discard();
                div_workers_flush(div_workers, div_count, false);
                div_guard_until = monotonic_ms() + rxdiv_branch_delay_ms(1) + DIV_TX_GUARD_MS;
            }
            was_tx = false;
        }

        /* Bound the RX capture backlog (issue #81 follow-up: 100% CPU and
         * decode latency growing to minutes). read_buffer() blocks when idle,
         * so an idle modem sits near 0% CPU. But if the two parallel decoders
         * cannot keep up with the 8 kHz input, the capture ring fills, the loop
         * stops blocking, one core pegs, and decode latency grows without bound
         * (frames get decoded minutes after they arrived). Audio that stale is
         * already past every ARQ ack and turnaround deadline, so decoding it
         * cannot help the link. Drop it and reset the decoder accumulators, the
         * same way the was_tx turnaround flush above does.
         *
         * Skipped under a virtual clock (-x sock): there, ARQ deadlines only
         * advance as the lockstep transport delivers blocks, so backlogged
         * audio is never past a deadline — and the transport backpressures the
         * sim to keep the backlog bounded, so flushing would just destroy
         * valid RX samples. */
        int backlog_cap = rx_burst_capacity_samples();
        if (!virtual_clock_enabled() &&
            size_buffer(capture_buffer) >
            (size_t)backlog_cap * sizeof(int32_t))
        {
            HLOGW("modem-rx",
                  "RX backlog exceeded ~%d s cap; flushing stale audio to catch up",
                  backlog_cap / 8000);
            clear_buffer(capture_buffer);
            /* A flush must reach the workers' rings too, or stale audio the
             * dispatcher already handed on would still be decoded -- the S1
             * was_tx bug, one level further down the pipe.  The workers reset
             * their own demod_count, since they own it. */
            rx_pair_flush(&pair);
            atomic_store(&w_ctrl.flush_req, true);
            atomic_store(&w_pay.flush_req, true);
            atomic_store(&w_listen.flush_req, true);
            atomic_store(&w_listen_alt.flush_req, true);
            atomic_store(&w_sc[0].flush_req, true);
            atomic_store(&w_sc[1].flush_req, true);
            for (int t = 0; t < monitor_count; t++)
                atomic_store(&monitor_workers[t].flush_req, true);
            rx_blanker_flush(blanker);
        }

        atomic_store(&w_pay.mode, payload_mode);
        atomic_store(&w_ctrl.policy_ready, arq_policy_ready);
        atomic_store(&w_pay.policy_ready,  arq_policy_ready);
        atomic_store(&w_listen.policy_ready, arq_policy_ready);
        atomic_store(&w_listen_alt.policy_ready, arq_policy_ready);
        atomic_store(&w_sc[0].policy_ready, arq_policy_ready);
        atomic_store(&w_sc[1].policy_ready, arq_policy_ready);
        int accept_floor = arq_policy_ready ? arq_snapshot.accept_floor_mode : -1;
        atomic_store(&w_listen.accept_floor, accept_floor);
        atomic_store(&w_listen_alt.accept_floor, accept_floor);

        /* The MFSK call listener only runs while a CALL can arrive on MFSK and
         * nothing else would decode it.  Leaving that state drops what it
         * holds, so a later listening spell starts from fresh audio. */
        int listen_mode = arq_policy_ready && arq_snapshot.listen_floor_mode
                        ? arq_snapshot.listen_floor_mode : MERCURY_MODE_MFSK;
        bool feed_listen = modem_codec_valid(&w_listen.own_codec) &&
                           arq_policy_ready && arq_snapshot.listening_for_calls &&
                           payload_mode != listen_mode;
        if (listen_mode != atomic_load(&w_listen.mode))
        {
            /* the station's bandwidth changed: what is buffered was for the
             * other geometry */
            atomic_store(&w_listen.mode, listen_mode);
            atomic_store(&w_listen.flush_req, true);
        }
        if (listen_fed && !feed_listen)
            atomic_store(&w_listen.flush_req, true);
        listen_fed = feed_listen;
        /* A spell of listening ended since the last chunk, even if the next
         * one has already begun: a scanning host's LISTEN OFF and LISTEN ON
         * come 1 ms apart, inside one 20 ms chunk, so the feed above never
         * stops.  What the listeners hold was heard before the hop, most
         * likely on another channel: decoded now, the CALL was answered on
         * the wrong one (on air, KG9NI -> K7EK, 1.9.22: an MFSK CALL decoded
         * 2.5 s after the hop, its ACCEPT unheard, BPQ32 held 2 min there). */
        if (have_arq_snapshot)
        {
            if (listen_spells_known && arq_snapshot.listen_spells_ended != listen_spells_seen)
            {
                atomic_store(&w_listen.flush_req, true);
                atomic_store(&w_listen_alt.flush_req, true);
                atomic_store(&w_sc[0].flush_req, true);
                atomic_store(&w_sc[1].flush_req, true);
                if (div_count)
                    div_workers_flush(&div_workers[DIV_LISTEN], 2, false);
            }
            /* ...and when it ended with the radio back to the host, the
             * control and payload decoders too: the DATAC16 CALL decoder kept
             * a frame across the hop, and a CALL that ended 1.4-1.9 s after
             * it was answered on the wrong channel (K7EK <- KG9NI-7, 1.9.22,
             * 2026-11-07, twice; BPQ32 held there ~2 min each time).  Not when
             * a session follows: the control decoder carries it.
             *
             * Their sync goes too.  The codec keeps what it has demodulated of
             * a frame: emptying the ring alone, a CALL 2.5 s into its 3.7 s
             * still decoded on a bench, from the audio after the hop. */
            if (listen_spells_known && arq_snapshot.listen_releases != listen_releases_seen)
            {
                rx_worker_t *drop[] = { &w_ctrl, &w_pay, &w_listen, &w_listen_alt, &w_sc[0], &w_sc[1] };
                rx_pair_flush(&pair);
                for (size_t k = 0; k < sizeof(drop) / sizeof(drop[0]); k++)
                {
                    atomic_store(&drop[k]->unsync_req, true);
                    atomic_store(&drop[k]->flush_req, true);
                }
                div_workers_flush(div_workers, div_count, true);
            }
            listen_spells_seen    = arq_snapshot.listen_spells_ended;
            listen_releases_seen  = arq_snapshot.listen_releases;
            listen_spells_known   = true;
        }
        /* ...and the other floor, for a caller at the other bandwidth */
        int alt_mode = listen_mode == MERCURY_MODE_MFSK_N32 ? MERCURY_MODE_MFSK : MERCURY_MODE_MFSK_N32;
        bool feed_listen_alt = modem_codec_valid(&w_listen_alt.own_codec) &&
                               arq_policy_ready && arq_snapshot.listening_for_calls &&
                               payload_mode != alt_mode;
        if (alt_mode != atomic_load(&w_listen_alt.mode))
        {
            atomic_store(&w_listen_alt.mode, alt_mode);
            atomic_store(&w_listen_alt.flush_req, true);
        }
        if (listen_alt_fed && !feed_listen_alt)
            atomic_store(&w_listen_alt.flush_req, true);
        listen_alt_fed = feed_listen_alt;
        /* ...and the short connect frames at both floors' geometries, while
         * a CALL can arrive (not a session's floor listening): a caller with
         * arq:short_connect sends its MFSK CALLs on them first. */
        bool feed_sc[2];
        for (int k = 0; k < 2; k++)
        {
            int own_geom = mercury_mode_mfsk_geom(arq_policy_ready && arq_snapshot.listen_floor_mode
                                                  ? arq_snapshot.listen_floor_mode : MERCURY_MODE_MFSK);
            bool narrow = (own_geom == MERCURY_MODE_MFSK_N32) != (k == 1);
            int sc_mode = narrow ? MERCURY_MODE_MFSK_N32_SC : MERCURY_MODE_MFSK_SC;
            feed_sc[k] = modem_codec_valid(&w_sc[k].own_codec) && arq_policy_ready &&
                         arq_snapshot.listening_for_calls && payload_mode != sc_mode;
            if (sc_mode != atomic_load(&w_sc[k].mode))
            {
                atomic_store(&w_sc[k].mode, sc_mode);
                atomic_store(&w_sc[k].flush_req, true);
            }
            if (sc_fed[k] && !feed_sc[k])
                atomic_store(&w_sc[k].flush_req, true);
            sc_fed[k] = feed_sc[k];
        }

        /* Monitor-mode transitions: start/stop the per-mode passive decoders
         * when the host toggles MONITOR. */
        if (modem_get_monitor_enabled() && !monitor_active)
        {
            monitor_count = monitor_workers_start(monitor_workers, MONITOR_MODE_COUNT);
            monitor_active = true;
            if (monitor_count > 0)
                HLOGI("modem-rx", "Monitor mode ON: decoding %d modes in parallel",
                      monitor_count);
            else
                HLOGW("modem-rx", "Monitor mode ON, but no monitor decoder could start");
        }
        else if (!modem_get_monitor_enabled() && monitor_active)
        {
            monitor_workers_stop(monitor_workers, monitor_count);
            monitor_count = 0;
            monitor_active = false;
            HLOGI("modem-rx", "Monitor mode OFF");
        }

        int chunk_samples = RX_DECODE_CHUNK_SAMPLES;

        if (capture_cap < chunk_samples)
        {
            int32_t *new_i32 = (int32_t *)realloc(capture_i32, sizeof(int32_t) * (size_t)chunk_samples);
            int16_t *new_i16 = (int16_t *)realloc(capture_i16, sizeof(int16_t) * (size_t)chunk_samples);
            if (!new_i32 || !new_i16)
            {
                HLOGE("modem-rx", "Failed to allocate dual-decoder capture buffers");
                free(new_i32 ? new_i32 : capture_i32);
                free(new_i16 ? new_i16 : capture_i16);
                capture_i32 = NULL;
                capture_i16 = NULL;
                break;
            }
            capture_i32 = new_i32;
            capture_i16 = new_i16;
            if (notch)
            {
                int16_t *new_n = (int16_t *)realloc(notched_i16, sizeof(int16_t) * (size_t)chunk_samples);
                if (!new_n)
                {
                    /* receive on without the notch rather than stop */
                    HLOGE("modem-rx", "Failed to allocate the notch's output buffer: notch off");
                    rx_notch_free(notch);
                    notch = NULL;
                    free(notched_i16);
                    notched_i16 = NULL;
                }
                else
                    notched_i16 = new_n;
            }
            if (blanker)
            {
                int16_t *new_b = (int16_t *)realloc(blanked_i16, sizeof(int16_t) * (size_t)chunk_samples);
                if (!new_b)
                {
                    HLOGE("modem-rx", "Failed to allocate the blanker's buffer: blanker off");
                    rx_blanker_free(blanker);
                    blanker = NULL;
                    free(blanked_i16);
                    blanked_i16 = NULL;
                }
                else
                    blanked_i16 = new_b;
            }
            capture_cap = chunk_samples;
        }

        {
            uint64_t t0 = monotonic_ms();
            read_buffer(capture_buffer,
                        (uint8_t *)capture_i32,
                        sizeof(int32_t) * (size_t)chunk_samples);
            uint64_t t1 = monotonic_ms();
            rx_diag_read_time_ms += (t1 - t0);
        }
        rx_diag_iterations++;
        rx_diag_total_samples += chunk_samples;
        /* Diagnosis: how much audio the capture path actually delivers, once
         * per 8000 samples (1 s).  A plane that decodes nothing while this
         * ticks is starved downstream; this silent means nothing arrives. */
#ifdef ARQ_TRACE_ENABLED
        {
            static int dbg_cap;
            dbg_cap += chunk_samples;
            if (dbg_cap >= 8000) {
                ARQ_TRACE(ARQ_TR_TX_START, 0xff, 0, (uint16_t)(dbg_cap / 100));
                dbg_cap = 0;
            }
        }
#endif
        for (int i = 0; i < chunk_samples; i++)
        {
            capture_i16[i] = (int16_t)(capture_i32[i] >> 16);
        }
        rx_dump_chunk(capture_i16, chunk_samples);

        /* After the dump, so a recording stays raw; before the tee, so every
         * plane, the monitor decoders and the pattern-ACK detector get the
         * same audio.  Into its own buffer: capture_i16 stays raw for the
         * channel-busy detector and the waterfall below (a steady carrier is
         * someone on the channel; review of upstream PR 703). */
        int16_t *dec_i16 = capture_i16;
        if (notch)
        {
            rx_notch_process_into(notch, capture_i16, notched_i16, chunk_samples);
            dec_i16 = notched_i16;
            if (notch->engaged != notch_engaged_seen || notch->released != notch_released_seen)
            {
                float nf[RX_NOTCH_MAX];
                int nn = rx_notch_active(notch, nf, RX_NOTCH_MAX);
                char msg[96] = "none";
                int off = 0;
                for (int q = 0; q < nn && off < (int)sizeof(msg) - 16; q++)
                    off += snprintf(msg + off, sizeof(msg) - (size_t)off, "%s%.1f Hz", q ? ", " : "", (double)nf[q]);
                HLOGD("modem-rx", "carrier notch: %s", msg);
                notch_engaged_seen = notch->engaged;
                notch_released_seen = notch->released;
            }
        }
        /* After the notch: a carrier under the impulses would raise the
         * floor the blanker measures them against. */
        if (blanker)
        {
            memcpy(blanked_i16, dec_i16, sizeof(int16_t) * (size_t)chunk_samples);
            rx_blanker_process(blanker, blanked_i16, chunk_samples);
            dec_i16 = blanked_i16;
            uint64_t now_ms = monotonic_ms();
            if (now_ms - blanker_logged_at >= 60000)
            {
                if (blanker_logged_at)
                    HLOGD("modem-rx", "impulse blanker: %llu impulses, %.2f %% of the audio blanked so far",
                          (unsigned long long)blanker->impulses,
                          blanker->n ? 100.0 * (double)blanker->blanked / (double)blanker->n : 0.0);
                blanker_logged_at = now_ms;
            }
        }

        /* Tee the chunk to both planes.  A worker that has fallen behind
         * overflows its own ring: drop there and log, never block the
         * dispatcher (that would let a slow payload decoder starve control,
         * which is the failure this whole split exists to avoid). */
        size_t tee_bytes = sizeof(int16_t) * (size_t)chunk_samples;
        rx_worker_t *tee[6] = { &w_ctrl, &w_pay, NULL, NULL, NULL, NULL };
        int ntee = 2;
        if (feed_listen)
            tee[ntee++] = &w_listen;
        if (feed_listen_alt)
            tee[ntee++] = &w_listen_alt;
        for (int k = 0; k < 2; k++)
            if (feed_sc[k])
                tee[ntee++] = &w_sc[k];
        int dropped_capacity = 0;
        rx_pair_begin(&pair, chunk_samples);
        for (int t = 0; t < ntee; t++)
        {
            if (circular_buf_free_size(tee[t]->ring) < tee_bytes)
            {
                if (t < 2) dropped_capacity = ring_bytes / (int)sizeof(int16_t);
                long d = atomic_fetch_add(&tee[t]->dropped_samples, chunk_samples)
                         + chunk_samples;
                if ((d / chunk_samples) % 64 == 1)
                    HLOGW("modem-rx",
                          "decoder ring full (mode=%d): dropped %ld samples so far",
                          atomic_load(&tee[t]->mode), d);
                continue;
            }
            write_buffer(tee[t]->ring, (uint8_t *)dec_i16, tee_bytes);
        }
        rx_pair_publish(&pair, dropped_capacity,
                        atomic_load(&w_ctrl.flush_req) || atomic_load(&w_pay.flush_req));

        /* Tee the same chunk to the monitor decoders (one per mode). */
        for (int t = 0; t < monitor_count; t++)
        {
            rx_worker_t *w = &monitor_workers[t];
            if (circular_buf_free_size(w->ring) < tee_bytes)
            {
                long d = atomic_fetch_add(&w->dropped_samples, chunk_samples)
                         + chunk_samples;
                if ((d / chunk_samples) % 64 == 1)
                    HLOGW("modem-rx",
                          "monitor ring full (mode=%d): dropped %ld samples so far",
                          atomic_load(&w->mode), d);
                continue;
            }
            write_buffer(w->ring, (uint8_t *)dec_i16, tee_bytes);
        }

        /* Receive diversity: the extra receiver's audio to its planes, each
         * on its main counterpart's mode and fed when that one is. */
        if (div_count)
        {
            atomic_store(&div_workers[DIV_CTRL].mode, atomic_load(&w_ctrl.mode));
            atomic_store(&div_workers[DIV_PAY].mode, payload_mode);
            atomic_store(&div_workers[DIV_LISTEN].mode, listen_mode);
            atomic_store(&div_workers[DIV_LISTEN_ALT].mode, alt_mode);
            for (int t = 0; t < DIV_PLANES; t++)
                atomic_store(&div_workers[t].policy_ready, arq_policy_ready);
            if (div_listen_fed && !feed_listen)
                atomic_store(&div_workers[DIV_LISTEN].flush_req, true);
            if (div_listen_alt_fed && !feed_listen_alt)
                atomic_store(&div_workers[DIV_LISTEN_ALT].flush_req, true);
            div_listen_fed = feed_listen;
            div_listen_alt_fed = feed_listen_alt;
            bool feed[DIV_PLANES] = { true, true, feed_listen, feed_listen_alt };

            uint64_t now = monotonic_ms();
            if (now < div_guard_until)
                rx_extra_discard();
            else
            {
                int n;
                while ((n = rx_extra_read(div_buf, DIV_READ_MAX, NULL)) > 0)
                {
                    size_t bytes = sizeof(int16_t) * (size_t)n;
                    for (int t = 0; t < DIV_PLANES; t++)
                    {
                        rx_worker_t *w = &div_workers[t];
                        if (!feed[t])
                            continue;
                        if (circular_buf_free_size(w->ring) < bytes)
                        {
                            long d = atomic_fetch_add(&w->dropped_samples, n) + n;
                            if ((d / 8000) != ((d - n) / 8000))
                                HLOGW("modem-rx", "extra receiver: decoder ring full (mode=%d): "
                                      "dropped %ld samples so far", atomic_load(&w->mode), d);
                            continue;
                        }
                        write_buffer(w->ring, (uint8_t *)div_buf, bytes);
                    }
                }
            }

            /* Not a link-quality source either: its frames carry their own
             * SNR, and its decoders' sync must not move ARQ's timing. */
            rx_metrics_accum_t ignored = {0};
            for (int t = 0; t < DIV_PLANES; t++)
                rx_worker_take_metrics(&div_workers[t], &ignored);

            uint64_t last = rx_extra_last_packet_ms();
            if (!div_stream_up && last && now - last < DIV_STREAM_LOST_MS)
            {
                div_stream_up = true;
                HLOGI("modem-rx", "extra receiver: audio arriving");
            }
            else if (div_stream_up && now - last >= DIV_STREAM_LOST_MS)
            {
                div_stream_up = false;
                HLOGW("modem-rx", "extra receiver: no audio for %d s", DIV_STREAM_LOST_MS / 1000);
            }
            if (now >= div_report_at)
            {
                div_report_at = now + DIV_REPORT_MS;
                rxdiv_stats_t st;
                rxdiv_get_stats(&st);
                if (st.delivered[1] || st.dropped[1] || st.dropped[0])
                    HLOGI("modem-rx", "receive diversity: %u frames only the extra receiver "
                          "decoded, %u heard by both; %u came from it first (%u answered "
                          "from it, %u data only); its delay %d ms (%s)",
                          st.delivered[1] - st.dropped[0] - st.again[1],
                          st.dropped[0] + st.dropped[1] + st.again[1],
                          atomic_load(&g_div_first_answered) + atomic_load(&g_div_first_data),
                          atomic_load(&g_div_first_answered), atomic_load(&g_div_first_data),
                          rxdiv_branch_delay_signed_ms(1),
                          rxdiv_branch_delay_measured(1) ? "measured" : "assumed");
            }
        }

        /* --- Pattern ACK detector (3rd consumer) ---
         * A Welch-Costas pattern ACK carries no coded header, so neither freedv
         * decoder sees it.  Accumulate the 8 kHz passband chunks in a window
         * and look for ack/break; on a match synthesize an ARQ_EV_RX_PATTERN
         * (pattern_break for the BREAK kind).
         *
         * The window paces itself to one scan per burst of new audio; see
         * mfsk_pattern_window_push().  This used to correlate a three-burst
         * window on EVERY 160-sample chunk -- 4.5 s of CPU per second of audio
         * -- and the RX loop fell so far behind that a pattern ACK arriving
         * well inside its window was processed after it closed.  That is how
         * a turn handover failed about half the time with every ACK sent.
         *
         * Opening a new ACK window discards what the last one left behind: an
         * unmatched burst from the PREVIOUS exchange would otherwise be found
         * now and reported as this frame's ACK. */
        /* In a carousel session the detector runs throughout -- it is cheap
         * now (mfsk_stream_det) -- for the peer's NAV headers; ACK and BREAK
         * still count only while one is due, and only from a burst that began
         * after it became due: an unmatched burst of the PREVIOUS exchange
         * must not be taken for this frame's ACK. */
        bool pat_want = arq_policy_ready &&
                        (arq_snapshot.expect_pattern_ack || arq_snapshot.in_carousel);
        if (pat_want && !pat_armed)
            mfsk_pattern_window_reset(&pat_win);
        pat_armed = pat_want;
        bool ack_due = arq_policy_ready && arq_snapshot.expect_pattern_ack;
        if (ack_due && !ack_was_due)
            ack_due_from = mfsk_pattern_window_samples(&pat_win);
        ack_was_due = ack_due;

        if (pat_armed)
        {
            mfsk_pattern_ev_t pev[8];
            int npev = mfsk_pattern_window_events(&pat_win, dec_i16, chunk_samples, pev, 8);
            long long pat_now = mfsk_pattern_window_samples(&pat_win);
            int best = -1, best_kind = -1;
            for (int e = 0; e < npev; e++)
            {
                if (pev[e].kind >= MFSK_PAT_NAV(0))
                {
                    int cls = pev[e].kind - MFSK_PAT_NAV(0);
                    uint32_t age = (uint32_t)((pat_now - pev[e].start) * 1000 / FREEDV_FS_8000);
                    uint32_t hold = mfsk_nav_class_ms(cls);
                    HLOGD("modem-rx", "NAV rx class=%d age=%u ms hold=%u ms", cls, age, hold);
                    if (arq_snapshot.in_carousel)
                        arq_note_rx_nav(age, hold);
                    continue;
                }
                if (!ack_due || pev[e].start < ack_due_from)
                    continue;
                /* the higher score wins, as in mfsk_pattern_detect() */
                if (pev[e].score > best) { best = pev[e].score; best_kind = pev[e].kind; }
            }
            if (best_kind >= 0)
            {
                HLOGD("modem-rx", "Pattern ACK detected (%s)",
                      best_kind == MFSK_PAT_BREAK ? "ACK+TURN" : "ACK");
                arq_post_pattern_ack(best_kind == MFSK_PAT_BREAK);
            }
        }

        rx_metrics_accum_t metrics = {0};
        rx_metrics_accum_t m_ctrl = {0}, m_pay = {0};
        rx_worker_take_metrics(&w_ctrl, &m_ctrl);
        rx_worker_take_metrics(&w_pay,  &m_pay);
        rx_metrics_merge(&metrics, &m_ctrl);
        rx_metrics_merge(&metrics, &m_pay);
        /* A decoder that has just caught a preamble holds the channel busy
         * for one frame of its mode, sync or not (arq_note_rx_preamble). */
        bool ctrl_caught = rx_preamble_caught(&ctrl_was_sync, m_ctrl.reported, m_ctrl.sync != 0,
                                              m_ctrl.frame_decoded);
        bool pay_caught = rx_preamble_caught(&pay_was_sync, m_pay.reported, m_pay.sync != 0,
                                             m_pay.frame_decoded);
        if (arq_policy_ready)
        {
            if (ctrl_caught)
                arq_note_rx_preamble(atomic_load(&w_ctrl.mode));
            if (pay_caught)
                arq_note_rx_preamble(atomic_load(&w_pay.mode));
            if (m_ctrl.frame_decoded || m_pay.frame_decoded)
                arq_note_rx_frame_done();
        }
        {
            /* The listener is not a link-quality source: it hears noise while
             * idle.  Drain its metrics so they do not accumulate; they only
             * say whether a CALL is arriving (modem_rx_frame_in_flight). */
            rx_metrics_accum_t m_listen = {0}, m_listen_alt = {0}, m_sc[2] = {{0}};
            rx_worker_take_metrics(&w_listen, &m_listen);
            rx_worker_take_metrics(&w_listen_alt, &m_listen_alt);
            for (int k = 0; k < 2; k++)
                rx_worker_take_metrics(&w_sc[k], &m_sc[k]);
            uint64_t now = monotonic_ms();
            rx_inflight_note(RX_INFLIGHT_CTRL, atomic_load(&w_ctrl.mode), &m_ctrl, now);
            rx_inflight_note(RX_INFLIGHT_LISTEN, atomic_load(&w_listen.mode), &m_listen, now);
            rx_inflight_note(RX_INFLIGHT_LISTEN_ALT, atomic_load(&w_listen_alt.mode),
                             &m_listen_alt, now);
            rx_inflight_note(RX_INFLIGHT_SC, atomic_load(&w_sc[0].mode), &m_sc[0], now);
            rx_inflight_note(RX_INFLIGHT_SC_ALT, atomic_load(&w_sc[1].mode), &m_sc[1], now);
            if (arq_policy_ready && (rx_inflight_call(RX_INFLIGHT_CTRL) ||
                                     rx_inflight_call(RX_INFLIGHT_LISTEN) ||
                                     rx_inflight_call(RX_INFLIGHT_LISTEN_ALT) ||
                                     rx_inflight_call(RX_INFLIGHT_SC) ||
                                     rx_inflight_call(RX_INFLIGHT_SC_ALT)))
                arq_note_call_in_flight();   /* a scanning host is held (#527) */
        }
        {
            /* The monitor decoders are also not a link-quality source: their
             * sync/SNR must not feed ARQ adaptation, so drain their metrics. */
            rx_metrics_accum_t ignored = {0};
            for (int t = 0; t < monitor_count; t++)
                rx_worker_take_metrics(&monitor_workers[t], &ignored);
        }

        if (arq_policy_ready)
        {
            arq_update_link_metrics(metrics.sync,
                                    metrics.snr_valid ? metrics.snr_est : NAN,
                                    metrics.rx_status,
                                    metrics.frame_decoded);
        }

        /* --- Update spectrum buffer for UI waterfall + channel-busy detect --- */
        /* Throttle FFT to match the 50 ms publish interval (~20 fps).  The FFT
         * is computed when either the UI waterfall (-W/UI) OR the channel-busy
         * detector needs it, so a headless station can still detect occupancy. */
        bool busy_on = atomic_load_explicit(&g_busy_enabled, memory_order_relaxed);
        /* Switched off while running (BUSYDETECT OFF): a host told BUSY ON
         * would otherwise hold it for good -- BPQ32 refuses its connects while
         * BUSY stands.  g_busy_state.busy is what the host was last told. */
        if (!busy_on && busy_was_on)
        {
            if (g_busy_state.busy)
            {
                tnc_send_busy(false);
                HLOGI("modem-rx", "channel CLEAR (busy detector switched off)");
            }
            atomic_store_explicit(&g_channel_busy, false, memory_order_relaxed);
            channel_busy_init(&g_busy_state);
        }
        /* Switched on (BUSYDETECT ON): the spectrum average was not kept
         * while it was off, and its first frames seed a floor far under the
         * noise -- a false BUSY within 0.4 s on a bench.  Let it settle. */
        if (busy_on && !busy_was_on)
        {
            channel_busy_init(&g_busy_state);
            uint64_t until = monotonic_ms() + BUSY_HOP_HOLDOFF_MS;
            if (until > busy_holdoff_until_ms)
                busy_holdoff_until_ms = until;
        }
        busy_was_on = busy_on;
        /* The host moved the radio (a scan hop): the floor learned on the
         * last channel does not hold on this one.  Take it afresh once the
         * radio has retuned (modem_busy_channel_changed). */
        /* Only with busy_reseed_on_hop: the request is made only then. */
        if (atomic_exchange_explicit(&g_busy_reseed_req, false, memory_order_relaxed))
        {
            channel_busy_reseed(&g_busy_state);
            uint64_t until = monotonic_ms() + BUSY_HOP_HOLDOFF_MS;
            if (until > busy_holdoff_until_ms)
                busy_holdoff_until_ms = until;
            if (busy_on)
                HLOGD("modem-rx", "busy detector: new channel, floor re-seeds in %d ms",
                      BUSY_HOP_HOLDOFF_MS);
        }
        if (atomic_load_explicit(&g_spectrum_enabled, memory_order_relaxed) || busy_on)
        {
            uint64_t now_ms = monotonic_ms();
            if (now_ms >= spectrum_next_ms)
            {
                spectrum_next_ms = now_ms + 50;

                /* Convert i16 samples to COMP for modem_stats_get_rx_spectrum */
                int spec_nin = chunk_samples;
                if (spec_nin > MODEM_STATS_NSPEC)
                    spec_nin = MODEM_STATS_NSPEC;
                static COMP rx_fdm[MODEM_STATS_NSPEC];
                for (int i = 0; i < spec_nin; i++)
                {
                    /* Pass raw i16 amplitude — modem_stats_get_rx_spectrum normalises
                     * against FDMDV_SCALE=825, not against 32768.  Dividing by 32768
                     * shifts the entire spectrum down by ~90 dB */
                    rx_fdm[i].real = (float)capture_i16[i];
                    rx_fdm[i].imag = 0.0f;
                }

                /* Snapshot of the spectrum + sample rate for out-of-lock use by
                 * the busy classifier (avoids holding g_spectrum_lock across it). */
                float busy_spec[MODEM_STATS_NSPEC];
                int   busy_sr = 8000;

                pthread_mutex_lock(&g_spectrum_lock);
                if (!g_spectrum_stats_inited)
                {
                    modem_stats_open(&g_spectrum_stats);
                    g_spectrum_stats_inited = true;
                }
                modem_stats_get_rx_spectrum(&g_spectrum_stats, g_rx_spectrum_dB,
                                            rx_fdm, spec_nin);
                g_spectrum_valid = true;
                g_spectrum_seq++;
                /* Determine sample rate from the modem */
                pthread_mutex_lock(&modem_pool_lock);
                if (modem_codec_valid(&modem->codec))
                    g_spectrum_sample_rate = modem->codec.be->sample_rate(modem->codec.ctx);
                pthread_mutex_unlock(&modem_pool_lock);
                if (spectrum_first_log)
                {
                    HLOGI("modem-rx", "Spectrum FFT active: nin=%d sr=%d dB[0]=%.1f",
                          spec_nin, g_spectrum_sample_rate, g_rx_spectrum_dB[0]);
                    spectrum_first_log = false;
                }
                if (busy_on)
                {
                    memcpy(busy_spec, g_rx_spectrum_dB, sizeof(busy_spec));
                    busy_sr = g_spectrum_sample_rate;
                }
                pthread_mutex_unlock(&g_spectrum_lock);

                /* Channel-busy classification (RX-only: never while we key).
                 *
                 * Also never during a session.  The energy we would classify
                 * there is our own peer answering us, and the hosts that
                 * consume BUSY act on it -- BPQ32 and Winlink hold
                 * transmissions while it is asserted -- so reporting it would
                 * stall the very link that is running.  Clear a latched BUSY
                 * on the way in, or a host is left holding one for the whole
                 * QSO with no BUSY OFF to release it.
                 *
                 * The session lasts until the teardown is over, not just while
                 * CONNECTED: the FSM's listen-before-talk reads BUSY as the
                 * peer keyed, so a BUSY in DISCONNECTING holds our DISCONNECT
                 * frame up to the deferral cap (K7EK, 2026-11-06: 11 s, by
                 * which time BPQ had moved on and the peer never heard it). */
                if (busy_on && arq_get_trx() != TX && arq_link_has_peer())
                {
                    if (atomic_exchange_explicit(&g_channel_busy, false,
                                                 memory_order_relaxed))
                    {
                        channel_busy_init(&g_busy_state);
                        tnc_send_busy(false);
                        HLOGI("modem-rx", "channel CLEAR (in session: peer "
                              "traffic is not occupancy)");
                    }
                }
                else if (busy_on && arq_get_trx() != TX && now_ms >= busy_holdoff_until_ms)
                {
                    busy_cfg_t cfg;
                    pthread_mutex_lock(&g_busy_cfg_lock);
                    cfg = g_busy_cfg;
                    pthread_mutex_unlock(&g_busy_cfg_lock);

                    bool now_busy = false;
                    if (channel_busy_update(&g_busy_state, &cfg, busy_spec,
                                            MODEM_STATS_NSPEC, busy_sr, now_ms,
                                            &now_busy))
                    {
                        atomic_store_explicit(&g_channel_busy, now_busy,
                                              memory_order_relaxed);
                        tnc_send_busy(now_busy);
                        /* What made the verdict: one loud band is a tone,
                         * many a signal; a very quiet band at an edge is a
                         * receive filter narrower than the passband. */
                        const busy_state_t *bs = &g_busy_state;
                        HLOGI("modem-rx", "channel %s (floor=%.1f dB; peak %.1f dB "
                              "at %.0f Hz, %+.1f dB over the floor; quietest %.1f dB "
                              "at %.0f Hz; %d/%d bands over the threshold)",
                              now_busy ? "BUSY" : "CLEAR", bs->noise_floor_db,
                              bs->peak_db, bs->peak_hz,
                              bs->peak_db - bs->noise_floor_db,
                              bs->quiet_db, bs->quiet_hz,
                              bs->bands_over, bs->bands);
                    }
                }
            }
        }

        /* --- RX rate diagnostics every ~5 seconds --- */
        {
            uint64_t rx_now = monotonic_ms();
            uint64_t rx_elapsed = rx_now - rx_diag_start_ms;
            if (rx_elapsed >= 5000)
            {
#ifdef DEBUG_IO
                double sec = rx_elapsed / 1000.0;
                double rx_rate = rx_diag_total_samples / sec;
                double avg_read_ms = rx_diag_iterations ?
                    (double)rx_diag_read_time_ms / rx_diag_iterations : 0.0;
                size_t buf_used = size_buffer(capture_buffer);
                HLOGD("modem-rx",
                      "DIAG: %.1fs | iters=%u | consumed=%.0f samp/s (expect 8000) | avg_read_wait=%.1f ms | ringbuf_used=%zu B | chunk=%d",
                      sec, rx_diag_iterations, rx_rate, avg_read_ms,
                      buf_used, chunk_samples);
#endif /* DEBUG_IO */
                rx_diag_start_ms = rx_now;
                rx_diag_total_samples = 0;
                rx_diag_iterations = 0;
                rx_diag_read_time_ms = 0;
            }
        }
    }

    /* Stop and join the workers BEFORE releasing anything they touch.  Teardown
     * order is not cosmetic here: freeing a ring under a live worker is the
     * use-after-free class this project has hit before. */
    bool listen_started = atomic_load(&w_listen.running);
    bool listen_alt_started = atomic_load(&w_listen_alt.running);
    bool sc_started[2] = { atomic_load(&w_sc[0].running), atomic_load(&w_sc[1].running) };
    atomic_store(&w_ctrl.running, false);
    atomic_store(&w_pay.running,  false);
    atomic_store(&w_listen.running, false);
    atomic_store(&w_listen_alt.running, false);
    atomic_store(&w_sc[0].running, false);
    atomic_store(&w_sc[1].running, false);
    pthread_join(w_ctrl.tid, NULL);
    pthread_join(w_pay.tid,  NULL);
    if (listen_started)
        pthread_join(w_listen.tid, NULL);
    if (listen_alt_started)
        pthread_join(w_listen_alt.tid, NULL);
    for (int k = 0; k < 2; k++)
        if (sc_started[k])
            pthread_join(w_sc[k].tid, NULL);
    rx_decoder_dispose(&w_ctrl.state);
    rx_decoder_dispose(&w_pay.state);
    for (int l = 0; l < 4; l++)
    {
        rx_worker_t *w = l == 0 ? &w_listen : l == 1 ? &w_listen_alt : &w_sc[l - 2];
        rx_decoder_dispose(&w->state);
        if (modem_codec_valid(&w->own_codec))
        {
            modem_own_inst_release(w->own_codec.ctx);
            w->own_codec.be->close(w->own_codec.ctx);
        }
        if (modem_codec_valid(&w->own_narrow))
        {
            modem_own_inst_release(w->own_narrow.ctx);
            w->own_narrow.be->close(w->own_narrow.ctx);
        }
    }
    if (monitor_active)
    {
        monitor_workers_stop(monitor_workers, monitor_count);
        monitor_count = 0;
        monitor_active = false;
    }
    if (div_count)
    {
        atomic_store(&g_div_active, false);
        div_workers_stop(div_workers, div_pools, div_count);
        rx_extra_stop();
        rxdiv_stats_t st;
        rxdiv_get_stats(&st);
        HLOGI("modem-rx", "receive diversity: %u frames only the extra receiver decoded, "
              "%u heard by both, %u by the main radio alone, %u of our own heard back, "
              "%u delay measurements under the estimate; %u came from it first "
              "(%u answered from it, %u data only)",
              st.delivered[1] - st.dropped[0] - st.again[1],
              st.dropped[0] + st.dropped[1] + st.again[1],
              st.delivered[0] - st.dropped[1], st.own[1], st.delay_drops[1],
              atomic_load(&g_div_first_answered) + atomic_load(&g_div_first_data),
              atomic_load(&g_div_first_answered), atomic_load(&g_div_first_data));
    }
    free(div_buf);
    if (w_ctrl.ring) { free(w_ctrl.ring->buffer); circular_buf_free(w_ctrl.ring); }
    if (w_pay.ring)  { free(w_pay.ring->buffer);  circular_buf_free(w_pay.ring);  }
    if (w_listen.ring) { free(w_listen.ring->buffer); circular_buf_free(w_listen.ring); }
    if (w_listen_alt.ring) { free(w_listen_alt.ring->buffer); circular_buf_free(w_listen_alt.ring); }
    for (int k = 0; k < 2; k++)
        if (w_sc[k].ring) { free(w_sc[k].ring->buffer); circular_buf_free(w_sc[k].ring); }
    pthread_mutex_destroy(&w_ctrl.mlock);
    pthread_mutex_destroy(&w_pay.mlock);
    pthread_mutex_destroy(&w_listen.mlock);
    pthread_mutex_destroy(&w_listen_alt.mlock);
    for (int k = 0; k < 2; k++)
        pthread_mutex_destroy(&w_sc[k].mlock);

    free(capture_i32);
    free(capture_i16);
    free(notched_i16);
    rx_notch_free(notch);
    free(blanked_i16);
    rx_blanker_free(blanker);
    mfsk_pattern_window_free(&pat_win);

    pthread_mutex_lock(&g_spectrum_lock);
    if (g_spectrum_stats_inited)
    {
        modem_stats_close(&g_spectrum_stats);
        g_spectrum_stats_inited = false;
        g_spectrum_valid = false;
    }
    pthread_mutex_unlock(&g_spectrum_lock);

    return NULL;
}

/* --- Public API: get latest rx spectrum for UI waterfall --- */
int modem_get_rx_spectrum_seq(float *out_dB, int max_bins, uint64_t *seq_out)
{
    int sr = 0;
        /* Validate output buffer and requested number of bins */
    if (out_dB == NULL || max_bins <= 0) {
        return 0;
    }
    pthread_mutex_lock(&g_spectrum_lock);
    if (g_spectrum_valid)
    {
        /* Clamp max_bins to the valid range [0, MODEM_STATS_NSPEC] */
        int n = max_bins;
        if (n < 0) {
            n = 0;
        } else if (n > MODEM_STATS_NSPEC) {
            n = MODEM_STATS_NSPEC;
        }
        if (n > 0)
        {
            memcpy(out_dB, g_rx_spectrum_dB, (size_t)n * sizeof(float));
            sr = g_spectrum_sample_rate;
            if (seq_out)
                *seq_out = g_spectrum_seq;
        }
    }
    pthread_mutex_unlock(&g_spectrum_lock);
    return sr;
}

int modem_get_rx_spectrum(float *out_dB, int max_bins)
{
    return modem_get_rx_spectrum_seq(out_dB, max_bins, NULL);
}
