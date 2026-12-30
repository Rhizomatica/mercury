/* HERMES Modem - Mercury Configuration Utilities
 *
 * Copyright (C) 2026 Rhizomatica
 * Author: Pedro Messetti <pedromessetti.rhizomatica@gmail.com>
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

#ifndef CFG_UTILS_H_
#define CFG_UTILS_H_

#include <stdbool.h>
#include <stdint.h>
#include "../radio_io/radio_io.h"

/* Configuration keys (section:key) */
#define CFG_KEY_UI_ENABLED          "main:ui_enabled"
#define CFG_KEY_UI_PORT             "main:ui_port"
#define CFG_KEY_UI_PROTOCOL         "main:ui_protocol"
#define CFG_KEY_UI_TLS_CERT         "main:ui_tls_cert"
#define CFG_KEY_UI_TLS_KEY          "main:ui_tls_key"

/* Defaults for wss://.  Overridable because these are only reachable by root
 * on Linux and do not exist at all on Windows or macOS, which made wss://
 * impossible to actually use -- or test -- anywhere else. */
#define CFG_SSL_CERT "/etc/ssl/certs/hermes.radio.crt"
#define CFG_SSL_KEY  "/etc/ssl/private/hermes.radio.key"
#define CFG_KEY_WATERFALL_ENABLED   "main:waterfall_enabled"
/* Legacy radio keys.  Read indefinitely, but cfg_write emits [ptt]. */
#define CFG_KEY_RADIO_MODEL         "main:radio_model"
#define CFG_KEY_RADIO_DEVICE        "main:radio_device"
#define CFG_KEY_INPUT_DEVICE        "main:input_device"
#define CFG_KEY_OUTPUT_DEVICE       "main:output_device"
#define CFG_KEY_INPUT_DEVICE_NAME   "main:input_device_name"
#define CFG_KEY_OUTPUT_DEVICE_NAME  "main:output_device_name"
#define CFG_KEY_CAPTURE_CHANNEL     "main:capture_channel"
#define CFG_KEY_SOUND_SYSTEM        "main:sound_system"
#define CFG_KEY_ARQ_TCP_BASE_PORT   "main:arq_tcp_base_port"
#define CFG_KEY_BROADCAST_TCP_PORT  "main:broadcast_tcp_port"
#define CFG_KEY_CALLSIGN            "main:callsign"
#define CFG_KEY_VERBOSE             "main:verbose"
#define CFG_KEY_TRACE               "main:trace"
#define CFG_KEY_LOG_UTC             "main:log_utc"
#define CFG_KEY_LOG_MAX_MB          "main:log_max_mb"
#define CFG_LOG_MAX_MB_DEFAULT      20
#define CFG_LOG_MAX_MB_MAX          100000
#define CFG_KEY_LOG_DAILY           "main:log_daily"
#define CFG_KEY_LOG_KEEP_DAYS       "main:log_keep_days"
#define CFG_LOG_KEEP_DAYS_DEFAULT   30
#define CFG_LOG_KEEP_DAYS_MAX       100000
#define CFG_KEY_FREEDV_VERBOSITY    "main:freedv_verbosity"
#define CFG_KEY_HAMLIB_LOG_LEVEL    "main:hamlib_log_level"
#define CFG_KEY_RADIO_SERIAL_SPEED  "main:radio_serial_speed"
#define CFG_KEY_PTT_METHOD          "ptt:method"
#define CFG_KEY_PTT_DEVICE          "ptt:device"
#define CFG_KEY_PTT_LINE            "ptt:line"
#define CFG_KEY_PTT_INVERT          "ptt:invert"
#define CFG_KEY_PTT_CM108_GPIO      "ptt:cm108_gpio"
#define CFG_KEY_PTT_GPIO_CHIP       "ptt:gpio_chip"
#define CFG_KEY_PTT_GPIO_LINE       "ptt:gpio_line"
#define CFG_KEY_PTT_GPIO_INVERT     "ptt:gpio_invert"
#define CFG_KEY_PTT_HAMLIB_MODEL    "ptt:hamlib_model"
#define CFG_KEY_PTT_HAMLIB_SPEED    "ptt:hamlib_serial_speed"
#define CFG_KEY_PTT_HAMLIB_CONF     "ptt:hamlib_conf"
#define CFG_KEY_PTT_HAMLIB_LOG      "ptt:hamlib_log_level"
#define CFG_KEY_DISCONNECT_DRAIN_TIMEOUT_S "arq:disconnect_drain_timeout_s"
#define CFG_KEY_TX_GAIN_DB          "audio:tx_gain_db"
#define CFG_KEY_TX_DELAY_MS         "audio:tx_delay_ms"
#define CFG_KEY_PULSE_KEEPALIVE     "audio:pulse_keepalive"
#define CFG_KEY_RX_NOTCH            "audio:rx_notch"
#define CFG_KEY_RX_BLANKER          "audio:rx_blanker"
#define CFG_KEY_RX_EARLY_STOP       "audio:rx_early_stop"
#define CFG_KEY_RX_ACQ_FOLD         "audio:rx_acq_fold"
#define CFG_KEY_RT_PRIORITY         "audio:rt_priority"

/* Keep in step with AUDIO_RT_DEFAULT_PRIORITY (common/audio_rt.h).  0: off. */
#define CFG_RT_PRIORITY_DEFAULT     0
#define CFG_KEY_TNC_KEEPALIVE_S     "tnc:keepalive_s"
#define CFG_KEY_TNC_BUFFER_REPORT_MS "tnc:buffer_report_ms"
#define CFG_KEY_TNC_ABSORB_IDLE_DISCONNECT_S "tnc:absorb_idle_disconnect_s"
#define CFG_KEY_ARQ_RETRY_STAGGER_MS          "arq:retry_stagger_ms"
#define CFG_KEY_ARQ_SILENCE_FALLBACK_S        "arq:silence_fallback_s"
#define CFG_KEY_ARQ_CALL_MAX_S                "arq:call_max_s"
#define CFG_KEY_ARQ_CALL_MFSK500              "arq:call_mfsk500"
#define CFG_KEY_ARQ_CALL_SCANNING             "arq:call_scanning"
#define CFG_KEY_ARQ_SHORT_CONNECT             "arq:short_connect"
#define CFG_KEY_ARQ_ANSWER_BW500              "arq:answer_bw500"
#define CFG_KEY_ARQ_RUNG7                     "arq:rung7"
#define CFG_KEY_ARQ_STEADY_CLIMB              "arq:steady_climb"
#define CFG_KEY_ARQ_DEAF_MFSK_KEEP            "arq:deaf_mfsk_keep"
#define CFG_KEY_ARQ_FIRST_POLL_FLOOR          "arq:first_poll_floor"
#define CFG_KEY_ARQ_MFSK_TX_ONLY              "arq:mfsk_tx_only"
#define CFG_KEY_ARQ_MAX_KEYDOWN_S             "arq:max_keydown_s"
#define CFG_KEY_ARQ_STATION_ID                "arq:station_id"
#define CFG_KEY_BUSY_DETECT                   "channel:busy_detect"
#define CFG_KEY_BUSY_THRESHOLD_DB             "channel:busy_threshold_db"
/* The busy detector's ranges, whole units: the ini's and those of the
 * commands that set them while running (BUSYTHRESHOLD, BUSYHYSTERESIS,
 * BUSYDEBOUNCE, BUSYHANG). */
#define CFG_BUSY_THRESHOLD_DB_MIN             3
#define CFG_BUSY_THRESHOLD_DB_MAX             40
#define CFG_BUSY_HYSTERESIS_DB_MIN            0
#define CFG_BUSY_HYSTERESIS_DB_MAX            20
#define CFG_BUSY_ON_DEBOUNCE_MS_MIN           0
#define CFG_BUSY_ON_DEBOUNCE_MS_MAX           5000
#define CFG_BUSY_HANG_MS_MIN                  0
#define CFG_BUSY_HANG_MS_MAX                  10000
/* BUSY clears when the passband peak falls under the floor plus the release
 * level, busy_threshold_db less busy_hysteresis_db.  On plain noise the
 * loudest band already sits about 4 dB over the floor, so a release level
 * under 6 dB may never be reached and BUSY never clears; noisier channels
 * need more.  BUSYTHRESHOLD and BUSYHYSTERESIS refuse a pair under this
 * floor; the ini keeps one, with a warning. */
#define CFG_BUSY_RELEASE_DB_MIN               6
static inline bool cfg_busy_release_ok(long threshold_db, long hysteresis_db)
{
    return threshold_db - hysteresis_db >= CFG_BUSY_RELEASE_DB_MIN;
}
#define CFG_KEY_BUSY_HYSTERESIS_DB            "channel:busy_hysteresis_db"
#define CFG_KEY_BUSY_ON_DEBOUNCE_MS           "channel:busy_on_debounce_ms"
#define CFG_KEY_BUSY_HANG_MS                  "channel:busy_hang_ms"
#define CFG_KEY_BUSY_RESEED_ON_HOP            "channel:busy_reseed_on_hop"
#define CFG_KEY_STORE_ENABLED                 "store:enabled"
#define CFG_KEY_STORE_PATH                    "store:path"
#define CFG_KEY_STORE_MAX_MESSAGES            "store:max_messages"
#define CFG_KEY_DIV_ENABLED         "diversity:enabled"
#define CFG_KEY_DIV_UDP_PORT        "diversity:udp_port"
#define CFG_KEY_DIV_UDP_BIND        "diversity:udp_bind"
#define CFG_KEY_DIV_RATE            "diversity:sample_rate"
#define CFG_KEY_DIV_CHANNELS        "diversity:channels"
#define CFG_KEY_DIV_DELAY_MS        "diversity:delay_ms"
#define CFG_KEY_DIV_INPUT           "diversity:input"
#define CFG_KEY_DIV_RTP_GROUP       "diversity:rtp_group"
#define CFG_KEY_DIV_RTP_IFACE       "diversity:rtp_iface"
#define CFG_KEY_DIV_RTP_PORT        "diversity:rtp_port"
#define CFG_KEY_DIV_RTP_SSRC        "diversity:rtp_ssrc"
#define CFG_KEY_BEACON_ENABLE                 "beacon:enable"
#define CFG_KEY_BEACON_INTERVAL_S             "beacon:interval_s"
#define CFG_KEY_BEACON_GRID                   "beacon:grid"
#define CFG_KEY_BEACON_FREQUENCY_HZ           "beacon:frequency_hz"
#define CFG_KEY_BEACON_SERVICES               "beacon:services"
#define CFG_BEACON_INTERVAL_DEFAULT_S         900   /* = GW_BEACON_INTERVAL_*_S */
#define CFG_BEACON_INTERVAL_MIN_S             300   /* a floor, not a default */
#define CFG_BEACON_INTERVAL_MAX_S             14400
#define CFG_KEY_HL2_FREQUENCY_HZ    "hl2:frequency_hz"
#define CFG_KEY_HL2_RX_GAIN_DB      "hl2:rx_gain_db"
#define CFG_KEY_HL2_TX_DRIVE        "hl2:tx_drive"
#define CFG_KEY_HL2_PA              "hl2:pa"

/* Max stored callsign length incl. NUL — matches CALLSIGN_MAX_SIZE (arq.h). */
#define CFG_CALLSIGN_MAX_SIZE 16
/* ARQ session encryption (datalink_arq/arq_crypto.h).  Off by default:
 * amateur rules forbid encryption in many places.  The paths are the ones the
 * HERMES installer writes; they are config keys, not constants, so a station
 * can run as a normal user or on a system where /etc/mercury does not exist. */
#define CFG_KEY_COMPRESSION_MODE              "compression:mode"
#define CFG_KEY_CRYPTO_MODE                   "crypto:mode"
#define CFG_KEY_CRYPTO_KEY_FILE               "crypto:key_file"
#define CFG_KEY_CRYPTO_PEERS_DIR              "crypto:peers_dir"
#define CFG_KEY_CRYPTO_BROADCAST_KEY_FILE     "crypto:broadcast_key_file"

#define CFG_CRYPTO_DEFAULT_KEY_FILE           "/etc/mercury/station.key"
#define CFG_CRYPTO_DEFAULT_PEERS_DIR          "/etc/mercury/peers"
#define CFG_CRYPTO_DEFAULT_BROADCAST_KEY_FILE "/etc/mercury/broadcast.key"

/* Holds all values read from the init configuration file */
typedef struct {
    bool     ui_enabled;
    uint16_t ui_port;
    bool     tls_enabled;           /* false = ws, true = wss */
    char     tls_cert[512];         /* PEM certificate chain, wss only */
    char     tls_key[512];          /* PEM private key, wss only */
    char     compression_mode[16];  /* "host" | "off" (#506) */
    char     crypto_mode[16];       /* "off" | "optional" | "required" */
    char     crypto_key_file[512];
    char     crypto_peers_dir[512];
    char     crypto_broadcast_key_file[512];
    bool     waterfall_enabled;
    ptt_config_t ptt;               /* selected PTT method and backend config */
    char     input_device[512];
    char     output_device[512];
    /* The two devices' names when they were chosen: used to find a device
     * whose id is gone (Windows gives a USB codec a new id when it is
     * re-plugged or re-enumerated, under the same name). */
    char     input_device_name[512];
    char     output_device_name[512];
    int      capture_channel;       /* LEFT / RIGHT / STEREO */
    int      sound_system;          /* AUDIO_SUBSYSTEM_* or -1 for auto */
    int      arq_tcp_base_port;
    int      broadcast_tcp_port;
    char     callsign[CFG_CALLSIGN_MAX_SIZE]; /* default station callsign, used
                                               * when no client has set one  */
    bool     verbose;
    bool     trace;                 /* TRACE log level: raw decoded frame bytes */
    bool     log_utc;               /* text log timestamps in UTC (default: local) */
    int      log_max_mb;            /* log file cap: past it, moved to <file>.1 (0: none) */
    bool     log_daily;             /* a log file per UTC day; stamps in UTC (default: off) */
    int      log_keep_days;         /* finished days' files kept with log_daily (0: all) */
    int      freedv_verbosity;      /* 0..3 */
    int      disconnect_drain_timeout_s;/* ARQ: absolute cap (s) on how long an
                                    * app DISCONNECT stays deferred while
                                    * draining the last TX bytes. Default 45. */
    uint32_t removed_keys;              /* bit k: the file sets
                                         * cfg_removed_key_name(k), which this
                                         * version ignores (cfg_read)        */
    int      retry_stagger_ms;          /* ARQ: deterministic per-node retry
                                         * offset. 0 disables. Default 2000,
                                         * clamped 0..5000.                  */
    int      silence_fallback_s;        /* ARQ: seconds of silence before the
                                         * control moves to the MFSK floor.
                                         * Default 150, range 110..600.      */
    int      call_max_s;                /* ARQ: the longest a station calls,
                                         * seconds, whatever RETRIES says.
                                         * Default 300, 0 = no cap, max 3600. */
    bool     call_mfsk500;              /* ARQ: wider than 500 Hz, also CALL
                                         * on the 500 Hz MFSK (27 s frames).
                                         * Default true; false suits calling
                                         * scanning gateways.                */
    bool     short_connect;             /* ARQ: send and hear the short MFSK
                                         * connect frames */
    bool     call_scanning;             /* ARQ: repeat CALLs quickly, for
                                         * gateways that scan (#807).
                                         * Default false.                    */
    bool     answer_bw500;              /* ARQ: answer CALLs that advertise
                                         * 500 Hz.  Default true; false for
                                         * stations in the US ACDS segments. */
    bool     rung7;                     /* ARQ: ask for rung 7 (64-QAM) when
                                         * receiving.  Default false; a peer
                                         * that asks is still sent it.       */
    bool     steady_climb;              /* ARQ: on a steady link, climb sooner
                                         * (floor to MFSK2K from -8.5 dB as
                                         * read, MFSK to PSK3 within the
                                         * whole gate).
                                         * Default false.                    */
    bool     deaf_mfsk_keep;            /* ARQ: a receiver that hears the
                                         * peer's control only on MFSK keeps
                                         * an MFSK rung above the floor that
                                         * delivers.  Default false.         */
    bool     first_poll_floor;          /* ARQ: as the caller, a first poll
                                         * that goes unanswered goes again on
                                         * the MFSK floor, until the peer is
                                         * heard.  Default false.            */
    bool     mfsk_tx_only;              /* ARQ: transmit MFSK only (FSK-only
                                         * radios).  Default false.          */
    int      max_keydown_s;             /* ARQ: longest carousel round asked
                                         * for or sent, in s.  0 (default):
                                         * the protocol's 30 s; else 5..30.  */
    char     station_id[16];            /* ARQ: the station ID (#754),
                                         * "disabled", "allow" (default: the
                                         * host's CWID ON/OFF decides) or
                                         * "always_on".                      */
    float    tx_gain_db;            /* Linear-equivalent gain on the modulator
                                    * TX samples, in dB. 0.0 = no change.
                                    * Range -20.0 .. +20.0 (clamped). */
    int      tx_delay_ms;           /* Delay (ms) after PTT ON before audio is
                                    * sent to the playback device on TX.
                                    * Default 10 covers the local radio
                                    * relay's switch time; raise it to give a
                                    * slow external PTT more time to key up
                                    * before the signal starts. Clamped
                                    * 0..2000. */
    bool     pulse_keepalive;       /* PulseAudio: keep playback fed with
                                    * silence between transmissions (#591);
                                    * costs idle CPU, so off by default. */
    bool     rx_notch;              /* Automatic notch for steady carriers in
                                    * the captured audio, before every
                                    * decoder.  false (default): the audio
                                    * reaches the decoders as always. */
    bool     rx_blanker;            /* Impulse noise blanker before every
                                    * decoder (docs/RX-BLANKER-FINDINGS.md).
                                    * false (default): off. */
    bool     rx_early_stop;         /* Abandon LDPC decodes that are going
                                    * nowhere (DATAC1 only).  false
                                    * (default) runs every decode to its
                                    * limit, as always. */
    bool     rx_acq_fold;           /* Cheaper OFDM burst acquisition search
                                    * (docs/ACQ-FOLD-FINDINGS.md): the same
                                    * decisions as the stock search except
                                    * where two candidates tie to within
                                    * floating-point rounding.  false
                                    * (default): the stock search. */
    int      rt_priority;           /* SCHED_FIFO priority for the threads
                                    * that move audio to and from the device
                                    * (Linux and FreeBSD).  0 = off (the
                                    * default), 1..99; 20 is suggested.  The
                                    * MERCURY_RT_PRIORITY environment variable
                                    * overrides it.  See common/audio_rt.h. */
    int      tnc_keepalive_s;       /* IAMALIVE interval on the TNC control
                                    * port. Default 60, clamped 5..600.   */
    int      tnc_buffer_report_ms;  /* BUFFER report interval on the TNC
                                    * control port. Default 1000, clamped
                                    * 100..10000.                          */
    int      tnc_absorb_idle_disconnect_s; /* Answer OK to, and ignore, a
                                    * DISCONNECT that comes in a session with
                                    * no host data for this long (or with it
                                    * held back by a full TX queue), unless one came in the
                                    * last 60 s or one went through (Winlink Express
                                    * P2P inactivity timeout, #392).  Default
                                    * 0 (off); else 30..3600, 240 suggested. */
    bool     busy_detect;           /* Channel-busy detector on/off. Default
                                    * false (opt-in). Emits VARA "BUSY ON/OFF". */
    int      busy_threshold_db;     /* Passband peak dB above noise floor to
                                    * call BUSY. Default 10, clamped 3..40.  */
    int      busy_hysteresis_db;    /* Release hysteresis in dB. Default 3,
                                    * clamped 0..20.                          */
    int      busy_on_debounce_ms;   /* Sustain above threshold before BUSY.
                                    * Default 300, clamped 0..5000.           */
    int      busy_hang_ms;          /* Sustain below release before CLEAR.
                                     * Default 1500, clamped 0..10000.         */
    bool     busy_reseed_on_hop;    /* New noise floor at each scan hop (LISTEN
                                     * OFF). Default false.                    */
    bool     store_enabled;         /* Persist ARQ/broadcast chat messages to
                                     * disk. Default true.                     */
    char     store_path[512];       /* JSONL message-store path; empty = auto
                                     * (platform data dir).                    */
    int      store_max_messages;    /* In-memory history ring capacity.
                                     * Default 500, clamped 1..10000.          */
    /* [beacon]: the gateway beacon (modem/gw_beacon.h, discussion #553). */
    bool     beacon_enabled;        /* Default false (opt-in).                */
    int      beacon_interval_s;     /* Default 900; below 300 reads as 300,
                                     * above 14400 as 14400.                  */
    char     beacon_grid[8];        /* Maidenhead, 4 or 6 characters; "" =
                                     * none.                                  */
    uint32_t beacon_frequency_hz;   /* Dial frequency to announce; 0 = read
                                     * the radio's (CAT), or unknown.         */
    char     beacon_services[64];   /* Services offered, "rms,p2p" style (see
                                     * gw_beacon_services_parse); "" = not
                                     * said.                                  */
    /* -x hl2 (a Hermes-Lite 2 on the network; the radio's address is the
     * input device). */
    uint32_t hl2_frequency_hz;      /* dial frequency, USB. 0 = unset: the
                                     * radio receives but never transmits.  */
    int      hl2_rx_gain_db;        /* LNA gain, -12..+48. Default 20.       */
    int      hl2_tx_drive;          /* 0..255 (the HL2 uses 16 steps of
                                     * 0.5 dB). Default 128.                 */
    bool     hl2_pa;                /* the 5 W PA; off = the low-power
                                     * output. Default true.                 */
    /* Receive diversity (#532, docs/RX-DIVERSITY.md): an extra receiver's
     * audio, raw S16LE over UDP or RTP S16BE, decoded alongside the main
     * radio. */
    bool     div_enabled;           /* Default false: nothing changes.      */
    int      div_udp_port;          /* Default 7355 (GQRX's).               */
    char     div_udp_bind[64];      /* Default "" = every interface.        */
    int      div_rate;              /* Stream rate, Hz. Default 48000.      */
    int      div_channels;          /* 1 (default) or 2 (left used).        */
    int      div_delay_ms;          /* Assumed delay behind the main radio
                                     * until one is measured. Default 300,
                                     * clamped 0..5000.                      */
    char     div_input[8];          /* "udp" (default, GQRX) or "rtp"
                                     * (ka9q-radio, radiod).                 */
    char     div_rtp_group[128];    /* rtp: multicast group or unicast
                                     * address, numeric or a name.           */
    char     div_rtp_iface[32];     /* rtp: interface to join on; "" = the
                                     * system's choice.                      */
    int      div_rtp_port;          /* rtp: data port. Default 5004.        */
    uint32_t div_rtp_ssrc;          /* rtp: only this sender; 0 (default) =
                                     * the first heard.                      */
} mercury_config;

/* Load configuration from an INI file into |cfg|.
 * Fields not present in the file keep their existing values (normally the
 * defaults installed by cfg_set_defaults()).
 * Returns true on success, false if the file cannot be parsed. */
bool cfg_read(mercury_config *cfg, const char *ini_path);

/* The three TCP ports' usable ranges, in one place, so the file (cfg_read)
 * and the flags (-U, -p, -b) refuse the same values (the #746 review's
 * helper): ui_port takes 0 as "the default"; the ARQ base tops at 65534
 * because its data port is base+1. */
typedef enum {
    CFG_PORT_UI,         /* 0..65535 */
    CFG_PORT_ARQ_BASE,   /* 1..65534 */
    CFG_PORT_BROADCAST   /* 1..65535 */
} cfg_port_which;

/* In range for |which|? */
bool cfg_port_ok(long port, cfg_port_which which);

/* Log, one line a key, what the file at |ini_path| sets, and how that differs
 * from what the daemon runs with (|cfg|: the defaults, the file, then the
 * command line).  A key at its built-in default logs at DEBUG, the others at
 * INFO; a key a flag replaced, and one cfg_read did not take as written, says
 * what is in use; a key this version no longer reads, and one it never read (a
 * typo, or one with no [section] header), is named at WARN.  A key the file
 * does not write but whose value in use differs from what the file leaves it
 * at (a flag, or the UI) is logged at INFO as set at startup; a file that
 * cannot be re-read, or that no longer reads as it did, warns that it does
 * not name them.  |ini_path| NULL: no file, and only those are logged --
 * nothing at all on the defaults alone.
 * Call it once the logger is up (mercury_engine_init does). */
void cfg_log_settings(const char *ini_path, const mercury_config *cfg);

/* The name of the k-th [arq] key this version no longer reads (bit k of
 * mercury_config.removed_keys), or NULL past the last one. */
const char *cfg_removed_key_name(int k);

/* Write |cfg| to an INI file at |ini_path|.
 * Returns true on success, false if the file cannot be opened or a write or
 * the final flush fails (a full disk).  On false the file may be truncated. */
bool cfg_write(const mercury_config *cfg, const char *ini_path);

/* Create |ini_path| as a template: every setting cfg_write knows, at its
 * built-in default, commented out, under a header saying how to use it.  A
 * file of only comments reads as the defaults, so the defaults keep following
 * the version run.  Never replaces a file: false when one is already there,
 * or on any error (a partial file is removed). */
bool cfg_write_template(const char *ini_path);

/* Populate |cfg| with compile/runtime defaults. Call before cfg_read(). */
void cfg_set_defaults(mercury_config *cfg);

/* Map an AUDIO_SUBSYSTEM_* constant back to its CLI name ("alsa", "oss", ...).
 * Returns a static string; never NULL. */
const char *cfg_sound_system_name(int sys);

/* Map a sound-system name ("alsa", "pulse", ...) to the AUDIO_SUBSYSTEM_*
 * constant.  Returns -1 (auto) for unrecognised strings. */
int cfg_sound_system_parse(const char *name);

/* Canonical string conversion for PTT methods used by INI, CLI and UI. */
const char *cfg_ptt_method_name(ptt_method_t method);
bool cfg_ptt_method_parse(const char *name, ptt_method_t *method);
/* Select a method on a complete config.  In addition to parsing the method,
 * the legacy serial_rts alias restores its historical RTS/non-inverted
 * behavior so stale settings from another serial configuration cannot leak. */
bool cfg_ptt_config_set_method(ptt_config_t *config, const char *name);
const char *cfg_ptt_line_name(ptt_line_t line);
bool cfg_ptt_line_parse(const char *name, ptt_line_t *line);
const char *cfg_ptt_invert_name(bool invert_rts, bool invert_dtr);
bool cfg_ptt_invert_parse(const char *name, bool *invert_rts, bool *invert_dtr);

#endif /* CFG_UTILS_H_ */
