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

#include <iniparser.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <fcntl.h>
#include <unistd.h>

#include "cfg_utils.h"
#include "hermes_log.h"
#include "../audioio/audioio.h"
#include "../radio_io/radio_io.h"
#include "../data_interfaces/tcp_interfaces.h"
#include "../gui_interface/ui_communication.h"
#include "../datalink_arq/arq_protocol.h"
#include "message_store.h"

void cfg_set_defaults(mercury_config *cfg)
{
    cfg->ui_enabled         = false;
    cfg->ui_port            = UI_DEFAULT_PORT;       /* 10000  */
    cfg->bind_address[0]    = '\0';                  /* every interface, as before */
    cfg->tls_enabled        = false;                 /* ws     */
    snprintf(cfg->tls_cert, sizeof(cfg->tls_cert), "%s", CFG_SSL_CERT);
    snprintf(cfg->tls_key,  sizeof(cfg->tls_key),  "%s", CFG_SSL_KEY);
    snprintf(cfg->compression_mode, sizeof(cfg->compression_mode), "host");
    snprintf(cfg->crypto_mode, sizeof(cfg->crypto_mode), "off");
    snprintf(cfg->crypto_key_file, sizeof(cfg->crypto_key_file), "%s",
             CFG_CRYPTO_DEFAULT_KEY_FILE);
    snprintf(cfg->crypto_peers_dir, sizeof(cfg->crypto_peers_dir), "%s",
             CFG_CRYPTO_DEFAULT_PEERS_DIR);
    snprintf(cfg->crypto_broadcast_key_file, sizeof(cfg->crypto_broadcast_key_file),
             "%s", CFG_CRYPTO_DEFAULT_BROADCAST_KEY_FILE);
    cfg->waterfall_enabled  = true;
    cfg->ptt.method         = PTT_METHOD_NONE;
    cfg->ptt.device[0]      = '\0';
    cfg->ptt.serial_line       = PTT_LINE_RTS;
    cfg->ptt.serial_invert_rts = false;
    cfg->ptt.serial_invert_dtr = false;
    cfg->ptt.cm108_gpio        = PTT_CM108_GPIO_DEFAULT;
    snprintf(cfg->ptt.gpio_chip, sizeof(cfg->ptt.gpio_chip), "%s", PTT_GPIO_CHIP_DEFAULT);
    cfg->ptt.gpio_line         = PTT_GPIO_LINE_DEFAULT;
    cfg->ptt.gpio_invert       = false;
    cfg->ptt.hamlib_model   = RADIO_TYPE_NONE;
    cfg->ptt.hamlib_log_level = 0;
    cfg->ptt.hamlib_serial_speed = 0;
    cfg->ptt.hamlib_conf[0] = '\0';
    cfg->input_device[0]    = '\0';
    cfg->output_device[0]   = '\0';
    cfg->input_device_name[0]  = '\0';
    cfg->output_device_name[0] = '\0';
    cfg->capture_channel    = LEFT;
    cfg->sound_system       = -1;  /* auto: resolved by audioio_pick_default_subsystem() */
    cfg->arq_tcp_base_port  = DEFAULT_ARQ_PORT;       /* 8300   */
    cfg->broadcast_tcp_port = DEFAULT_BROADCAST_PORT; /* 8100  */
    cfg->callsign[0]        = '\0';                   /* unset: no default callsign */
    cfg->verbose            = false;
    cfg->trace              = false;
    cfg->log_utc            = false;
    cfg->log_max_mb         = CFG_LOG_MAX_MB_DEFAULT;
    cfg->log_daily          = false;
    cfg->log_keep_days      = CFG_LOG_KEEP_DAYS_DEFAULT;
    cfg->freedv_verbosity   = 0;
    cfg->disconnect_drain_timeout_s = ARQ_DISCONNECT_DRAIN_TIMEOUT_S_DEFAULT;
    cfg->tnc_keepalive_s = 60;
    cfg->tnc_buffer_report_ms = 1000;
    cfg->tnc_absorb_idle_disconnect_s = 0;
    cfg->tx_gain_db            = 0.0f;
    cfg->tx_delay_ms           = 10;
    cfg->pulse_keepalive       = false;
    cfg->rx_notch              = false;
    cfg->rx_blanker            = false;
    cfg->rx_early_stop         = false;
    cfg->rx_acq_fold           = false;
    cfg->rt_priority           = CFG_RT_PRIORITY_DEFAULT;
    cfg->retry_stagger_ms            = ARQ_RETRY_STAGGER_MS_DEFAULT;
    cfg->silence_fallback_s          = ARQ_SILENCE_FALLBACK_S_DEFAULT;
    cfg->call_max_s                  = ARQ_CALL_MAX_S_DEFAULT;
    cfg->call_mfsk500                = ARQ_CALL_MFSK500_DEFAULT;
    cfg->call_scanning               = ARQ_CALL_SCANNING_DEFAULT;
    cfg->short_connect                = ARQ_SHORT_CONNECT_DEFAULT;
    cfg->answer_bw500                = ARQ_ANSWER_BW500_DEFAULT;
    cfg->rung7                       = false;
    cfg->steady_climb                = false;
    cfg->deaf_mfsk_keep              = false;
    cfg->removed_keys                = 0;
    cfg->mfsk_tx_only                = false;
    cfg->max_keydown_s               = 0;
    snprintf(cfg->station_id, sizeof(cfg->station_id), "allow");
    cfg->busy_detect                 = false;
    cfg->busy_threshold_db           = 10;
    cfg->busy_hysteresis_db          = 3;
    cfg->busy_on_debounce_ms         = 300;
    cfg->busy_hang_ms                = 1500;
    cfg->busy_reseed_on_hop          = false;
    cfg->store_enabled               = true;
    cfg->store_path[0]               = '\0';
    cfg->store_max_messages          = MSG_STORE_DEFAULT_MAX_LINES;
    cfg->beacon_enabled              = false;
    cfg->beacon_interval_s           = CFG_BEACON_INTERVAL_DEFAULT_S;
    cfg->beacon_grid[0]              = '\0';
    cfg->beacon_frequency_hz         = 0;
    cfg->beacon_services[0]          = '\0';
    cfg->hl2_frequency_hz            = 0;
    cfg->hl2_rx_gain_db              = 20;
    cfg->hl2_tx_drive                = 128;
    cfg->hl2_pa                      = true;
    cfg->div_enabled                 = false;
    cfg->div_udp_port                = 7355;
    cfg->div_udp_bind[0]             = '\0';
    cfg->div_rate                    = 48000;
    cfg->div_channels                = 1;
    cfg->div_delay_ms                = 300;
    snprintf(cfg->div_input, sizeof(cfg->div_input), "udp");
    cfg->div_rtp_group[0]            = '\0';
    cfg->div_rtp_iface[0]            = '\0';
    cfg->div_rtp_port                = 5004;
    cfg->div_rtp_ssrc                = 0;
}

/* Map a sound-system name to the AUDIO_SUBSYSTEM_* constant.
 * Returns -1 (auto) for unrecognised strings. */
int cfg_sound_system_parse(const char *s)
{
    if (!s) return -1;
    if (!strcmp(s, "auto"))      return -1;
    if (!strcmp(s, "alsa"))      return AUDIO_SUBSYSTEM_ALSA;
    if (!strcmp(s, "pulse"))     return AUDIO_SUBSYSTEM_PULSE;
    if (!strcmp(s, "dsound"))    return AUDIO_SUBSYSTEM_DSOUND;
    if (!strcmp(s, "wasapi"))    return AUDIO_SUBSYSTEM_WASAPI;
    if (!strcmp(s, "oss"))       return AUDIO_SUBSYSTEM_OSS;
    if (!strcmp(s, "coreaudio")) return AUDIO_SUBSYSTEM_COREAUDIO;
    if (!strcmp(s, "aaudio"))    return AUDIO_SUBSYSTEM_AAUDIO;
    if (!strcmp(s, "shm"))       return AUDIO_SUBSYSTEM_SHM;
    if (!strcmp(s, "null"))      return AUDIO_SUBSYSTEM_NULL;
    if (!strcmp(s, "fifo"))      return AUDIO_SUBSYSTEM_FIFO;
    if (!strcmp(s, "sock"))      return AUDIO_SUBSYSTEM_SOCK;
    if (!strcmp(s, "rtp"))       return AUDIO_SUBSYSTEM_RTP;
    if (!strcmp(s, "hl2"))       return AUDIO_SUBSYSTEM_HL2;
    return -1;
}

/* Map a capture-channel name to LEFT / RIGHT / STEREO.
 * Returns LEFT for unrecognised strings. */
static int parse_capture_channel(const char *s)
{
    if (!s) return LEFT;
    if (!strcmp(s, "left")   || !strcmp(s, "LEFT"))   return LEFT;
    if (!strcmp(s, "right")  || !strcmp(s, "RIGHT"))  return RIGHT;
    if (!strcmp(s, "stereo") || !strcmp(s, "STEREO")) return STEREO;
    return LEFT;
}

const char *cfg_ptt_method_name(ptt_method_t method)
{
    switch (method) {
    case PTT_METHOD_NONE:       return "none";
    case PTT_METHOD_HAMLIB:     return "hamlib";
    case PTT_METHOD_SERIAL:     return "serial";
    case PTT_METHOD_CM108:      return "cm108";
    case PTT_METHOD_GPIO:       return "gpio";
    case PTT_METHOD_HERMES_SHM: return "hermes_shm";
    default:                    return "unknown";
    }
}

bool cfg_ptt_method_parse(const char *name, ptt_method_t *method)
{
    if (!name || !method) return false;
    if (!strcmp(name, "none"))            *method = PTT_METHOD_NONE;
    else if (!strcmp(name, "hamlib"))     *method = PTT_METHOD_HAMLIB;
    else if (!strcmp(name, "serial"))     *method = PTT_METHOD_SERIAL;
    else if (!strcmp(name, "cm108"))      *method = PTT_METHOD_CM108;
    else if (!strcmp(name, "gpio"))       *method = PTT_METHOD_GPIO;
    else if (!strcmp(name, "hermes_shm")) *method = PTT_METHOD_HERMES_SHM;
    /* "serial_rts" was the name before DTR and inversion existed.  Keep it
     * working -- it is already in people's mercury.ini -- as plain RTS. */
    else if (!strcmp(name, "serial_rts")) *method = PTT_METHOD_SERIAL;
    else return false;
    return true;
}

bool cfg_ptt_config_set_method(ptt_config_t *config, const char *name)
{
    if (!config || !cfg_ptt_method_parse(name, &config->method))
        return false;

    if (!strcmp(name, "serial_rts"))
    {
        config->serial_line = PTT_LINE_RTS;
        config->serial_invert_rts = false;
        config->serial_invert_dtr = false;
    }
    return true;
}

const char *cfg_ptt_line_name(ptt_line_t line)
{
    switch (line) {
    case PTT_LINE_DTR:  return "dtr";
    case PTT_LINE_BOTH: return "both";
    case PTT_LINE_RTS:
    default:            return "rts";
    }
}

bool cfg_ptt_line_parse(const char *name, ptt_line_t *line)
{
    if (!name || !line) return false;
    if (!strcmp(name, "rts"))       *line = PTT_LINE_RTS;
    else if (!strcmp(name, "dtr"))  *line = PTT_LINE_DTR;
    else if (!strcmp(name, "both")) *line = PTT_LINE_BOTH;
    else return false;
    return true;
}

/* invert = none | rts | dtr | both -- one key rather than two booleans,
 * because that is how the operator thinks about a cable. */
const char *cfg_ptt_invert_name(bool invert_rts, bool invert_dtr)
{
    if (invert_rts && invert_dtr) return "both";
    if (invert_rts)               return "rts";
    if (invert_dtr)               return "dtr";
    return "none";
}

bool cfg_ptt_invert_parse(const char *name, bool *invert_rts, bool *invert_dtr)
{
    if (!name || !invert_rts || !invert_dtr) return false;
    if (!strcmp(name, "none"))      { *invert_rts = false; *invert_dtr = false; }
    else if (!strcmp(name, "rts"))  { *invert_rts = true;  *invert_dtr = false; }
    else if (!strcmp(name, "dtr"))  { *invert_rts = false; *invert_dtr = true;  }
    else if (!strcmp(name, "both")) { *invert_rts = true;  *invert_dtr = true;  }
    else return false;
    return true;
}

/* [arq] keys this version no longer reads: the stop-and-wait plane's, and
 * the two guard intervals, which are fixed now.  A file that still sets one
 * loads as before; cfg_read notes which (removed_keys) and the engine warns
 * once the logger is up.  Saving the configuration from the UI drops them. */
static const char *const cfg_removed_keys[] = {
    "arq:no_progress_timeout_s",  "arq:data_retry_slots",
    "arq:mode_hold_after_downgrade_s", "arq:ladder_up_successes",
    "arq:retry_downgrade_threshold", "arq:keepalive_interval_s",
    "arq:keepalive_miss_limit",   "arq:peer_payload_hold_s",
    "arq:startup_max_s",          "arq:channel_guard_ms",
    "arq:iss_post_ack_guard_ms",
};
#define CFG_REMOVED_KEYS ((int)(sizeof(cfg_removed_keys) / sizeof(cfg_removed_keys[0])))

const char *cfg_removed_key_name(int k)
{
    if (k < 0 || k >= CFG_REMOVED_KEYS)
        return NULL;
    return cfg_removed_keys[k] + strlen("arq:");
}

/* The TCP ports' usable ranges in one place, so the file (cfg_read) and
 * the flags (-U, -p, -b) refuse the same values (the #746 review's
 * helper).  The ARQ base tops at 65534: its data port is base+1. */
bool cfg_port_ok(long port, cfg_port_which which)
{
    switch (which) {
    case CFG_PORT_UI:        return port >= 0 && port <= 65535;
    case CFG_PORT_ARQ_BASE:  return port >= 1 && port <= 65534;
    case CFG_PORT_BROADCAST: return port >= 1 && port <= 65535;
    }
    return false;
}

/* One reader for the three TCP-port keys.  Read as a long:
 * iniparser_getint has already cut the text to an int, and a multiple of
 * 2^32 lands inside the range once cut (4294975596 read as 8300 and was
 * used; 4295007296 read as 40000, a port nobody asked for).  Out of range
 * keeps the value before, said here and by the startup dump ("reads
 * as"), as the flag refuses it outright. */
static long cfg_read_port(dictionary *ini, const char *key, long current,
                          cfg_port_which which, const char *range_text,
                          const char *ini_path)
{
    const char *text = iniparser_getstring(ini, key, NULL);
    if (text == NULL)
        return current;

    char *end;
    long port = strtol(text, &end, 0);  /* preserve the ini's octal and hex syntax */
    if (end != text && *end == '\0' && cfg_port_ok(port, which))
        return port;
    fprintf(stderr, "cfg_read: invalid %s '%s' in %s (expected %s); keeping %ld\n",
            key, text, ini_path, range_text, current);
    return current;
}

/* One reader for the integer keys, as strict as their flags (-f, -H) and
 * as cfg_read_port: true, |*out| set, when the key is there and its text is
 * a whole number that fits an int -- decimal, or 0x hex and 0 octal as
 * iniparser reads them.  When it is there and is not ("2junk", "abc", empty,
 * past an int), false with a note on stderr, and the caller keeps the value
 * before; iniparser_getint read the numeric prefix, or 0, and a value past
 * an int wrapped.  Absent: false, silently.  |*out| is untouched when false;
 * the range is the caller's check. */
static bool cfg_get_int(dictionary *ini, const char *key, int *out,
                        const char *ini_path)
{
    const char *text = iniparser_getstring(ini, key, NULL);
    if (text == NULL)
        return false;

    char *end;
    errno = 0;
    long v = strtol(text, &end, 0);
    if (end == text || *end != '\0' || errno == ERANGE ||
        v < INT_MIN || v > INT_MAX) {
        fprintf(stderr, "cfg_read: invalid %s '%s' in %s (not a whole number); "
                "keeping the value before\n", key, text, ini_path);
        return false;
    }
    *out = (int) v;
    return true;
}

/* Read |ini| over |cfg|, whose fields already hold the defaults.  The
 * dictionary is the caller's: cfg_read loads it, the startup dump hands over
 * the one it loaded itself.  False when a value is refused, the reason on
 * stderr; |ini_path| only names the file in those messages. */
static bool cfg_read_dict(mercury_config *cfg, dictionary *ini, const char *ini_path)
{
    cfg->removed_keys = 0;
    for (int k = 0; k < CFG_REMOVED_KEYS; k++)
        if (iniparser_find_entry(ini, cfg_removed_keys[k]))
            cfg->removed_keys |= 1u << k;

    int b;
    int i;
    const char *s;

    b = iniparser_getboolean(ini, CFG_KEY_UI_ENABLED, cfg->ui_enabled ? 1 : 0);
    cfg->ui_enabled = (bool) b;

    /* 0 is "the default" (mercury_engine_init); anything past 65535 used
     * to wrap through the uint16_t, so 99999 listened on 34463.  Out of
     * range keeps the value before, said here and by the startup dump
     * ("reads as"), as -U refuses it on the command line.  Read as a long:
     * iniparser_getint has already cut the text to an int, and a multiple
     * of 2^32 lands inside the range once cut (4294967296 read as 0, which
     * is the default). */
    cfg->ui_port = (uint16_t) cfg_read_port(ini, CFG_KEY_UI_PORT, cfg->ui_port,
                                            CFG_PORT_UI, "0..65535, 0 for the default",
                                            ini_path);

    s = iniparser_getstring(ini, CFG_KEY_BIND_ADDRESS, NULL);
    if (s) {
        strncpy(cfg->bind_address, s, sizeof(cfg->bind_address) - 1);
        cfg->bind_address[sizeof(cfg->bind_address) - 1] = '\0';
    }

    s = iniparser_getstring(ini, CFG_KEY_UI_PROTOCOL, cfg->tls_enabled ? "wss" : "ws");
    cfg->tls_enabled = (s && !strcmp(s, "wss"));

    /* NULL as the fallback, not cfg->tls_cert: iniparser hands the default
     * straight back when the key is absent, and snprintf'ing a buffer onto
     * itself is undefined -- it emptied the path instead of keeping it. */
    s = iniparser_getstring(ini, CFG_KEY_UI_TLS_CERT, NULL);
    if (s && *s)
        snprintf(cfg->tls_cert, sizeof(cfg->tls_cert), "%s", s);

    s = iniparser_getstring(ini, CFG_KEY_UI_TLS_KEY, NULL);
    if (s && *s)
        snprintf(cfg->tls_key, sizeof(cfg->tls_key), "%s", s);

    b = iniparser_getboolean(ini, CFG_KEY_WATERFALL_ENABLED, cfg->waterfall_enabled ? 1 : 0);
    cfg->waterfall_enabled = (bool) b;

    /* Read the legacy radio-oriented keys first, then let an explicit [ptt]
     * section override them.  This supports old files as well as a simple
     * migration where only ptt.method was added by hand. */
    if (cfg_get_int(ini, CFG_KEY_RADIO_MODEL, &i, ini_path)) {
        if (i == RADIO_TYPE_SHM)
        {
            cfg->ptt.method = PTT_METHOD_HERMES_SHM;
            cfg->ptt.hamlib_model = RADIO_TYPE_NONE;
        }
        else if (i > 0)
        {
            cfg->ptt.method = PTT_METHOD_HAMLIB;
            cfg->ptt.hamlib_model = i;
        }
        else
        {
            cfg->ptt.method = PTT_METHOD_NONE;
            cfg->ptt.hamlib_model = RADIO_TYPE_NONE;
        }
    }

    s = iniparser_getstring(ini, CFG_KEY_RADIO_DEVICE, NULL);
    if (s) {
        strncpy(cfg->ptt.device, s, sizeof(cfg->ptt.device) - 1);
        cfg->ptt.device[sizeof(cfg->ptt.device) - 1] = '\0';
    }

    if (cfg_get_int(ini, CFG_KEY_HAMLIB_LOG_LEVEL, &i, ini_path) &&
        i >= 0 && i <= 6)
        cfg->ptt.hamlib_log_level = i;

    if (cfg_get_int(ini, CFG_KEY_RADIO_SERIAL_SPEED, &i, ini_path) &&
        i >= 0)
        cfg->ptt.hamlib_serial_speed = i;

    s = iniparser_getstring(ini, CFG_KEY_PTT_DEVICE, NULL);
    if (s) {
        strncpy(cfg->ptt.device, s, sizeof(cfg->ptt.device) - 1);
        cfg->ptt.device[sizeof(cfg->ptt.device) - 1] = '\0';
    }

    s = iniparser_getstring(ini, CFG_KEY_PTT_LINE, NULL);
    if (s && !cfg_ptt_line_parse(s, &cfg->ptt.serial_line)) {
        fprintf(stderr, "Invalid ptt.line '%s' in %s. Use rts, dtr, or both.\n",
                s, ini_path);
        return false;
    }

    s = iniparser_getstring(ini, CFG_KEY_PTT_INVERT, NULL);
    if (s && !cfg_ptt_invert_parse(s, &cfg->ptt.serial_invert_rts,
                                       &cfg->ptt.serial_invert_dtr)) {
        fprintf(stderr, "Invalid ptt.invert '%s' in %s. Use none, rts, dtr, or both.\n",
                s, ini_path);
        return false;
    }

    /* Parse the method after its serial options so the legacy serial_rts
     * spelling retains its fixed meaning: RTS only, not inverted. */
    s = iniparser_getstring(ini, CFG_KEY_PTT_METHOD, NULL);
    if (s && !cfg_ptt_config_set_method(&cfg->ptt, s)) {
        fprintf(stderr, "cfg_read: invalid PTT method '%s'\n", s);
        return false;
    }

    if (cfg_get_int(ini, CFG_KEY_PTT_CM108_GPIO, &i, ini_path) &&
        i >= 1 && i <= 4)
        cfg->ptt.cm108_gpio = i;

    s = iniparser_getstring(ini, CFG_KEY_PTT_GPIO_CHIP, NULL);
    if (s) {
        strncpy(cfg->ptt.gpio_chip, s, sizeof(cfg->ptt.gpio_chip) - 1);
        cfg->ptt.gpio_chip[sizeof(cfg->ptt.gpio_chip) - 1] = '\0';
    }

    /* A BCM line number: anything else (negative, "abc") keeps the default. */
    s = iniparser_getstring(ini, CFG_KEY_PTT_GPIO_LINE, NULL);
    if (s && *s) {
        char *end = NULL;
        long line = strtol(s, &end, 10);
        if (*end == '\0' && line >= 0 && line <= 1023)
            cfg->ptt.gpio_line = (unsigned int)line;
    }

    b = iniparser_getboolean(ini, CFG_KEY_PTT_GPIO_INVERT,
                             cfg->ptt.gpio_invert ? 1 : 0);
    cfg->ptt.gpio_invert = (bool)b;

    if (cfg_get_int(ini, CFG_KEY_PTT_HAMLIB_MODEL, &i, ini_path))
        cfg->ptt.hamlib_model = i;

    if (cfg_get_int(ini, CFG_KEY_PTT_HAMLIB_LOG, &i, ini_path) &&
        i >= 0 && i <= 6)
        cfg->ptt.hamlib_log_level = i;

    if (cfg_get_int(ini, CFG_KEY_PTT_HAMLIB_SPEED, &i, ini_path) &&
        i >= 0)
        cfg->ptt.hamlib_serial_speed = i;

    s = iniparser_getstring(ini, CFG_KEY_PTT_HAMLIB_CONF, NULL);
    if (s) {
        strncpy(cfg->ptt.hamlib_conf, s, sizeof(cfg->ptt.hamlib_conf) - 1);
        cfg->ptt.hamlib_conf[sizeof(cfg->ptt.hamlib_conf) - 1] = '\0';
    }

    s = iniparser_getstring(ini, CFG_KEY_INPUT_DEVICE, NULL);
    if (s) {
        strncpy(cfg->input_device, s, sizeof(cfg->input_device) - 1);
        cfg->input_device[sizeof(cfg->input_device) - 1] = '\0';
    }

    s = iniparser_getstring(ini, CFG_KEY_OUTPUT_DEVICE, NULL);
    if (s) {
        strncpy(cfg->output_device, s, sizeof(cfg->output_device) - 1);
        cfg->output_device[sizeof(cfg->output_device) - 1] = '\0';
    }

    s = iniparser_getstring(ini, CFG_KEY_INPUT_DEVICE_NAME, NULL);
    if (s)
        snprintf(cfg->input_device_name, sizeof(cfg->input_device_name), "%s", s);

    s = iniparser_getstring(ini, CFG_KEY_OUTPUT_DEVICE_NAME, NULL);
    if (s)
        snprintf(cfg->output_device_name, sizeof(cfg->output_device_name), "%s", s);

    s = iniparser_getstring(ini, CFG_KEY_CAPTURE_CHANNEL, NULL);
    if (s)
        cfg->capture_channel = parse_capture_channel(s);

    s = iniparser_getstring(ini, CFG_KEY_SOUND_SYSTEM, NULL);
    if (s)
        cfg->sound_system = cfg_sound_system_parse(s);

    /* Out of range keeps the value before, as the engine substitutes and
     * -p/-b refuse: read as ints, 4295007296 landed at 40000 and was
     * used -- a port nobody asked for (#746 review). */
    cfg->arq_tcp_base_port = (int) cfg_read_port(ini, CFG_KEY_ARQ_TCP_BASE_PORT,
                                                 cfg->arq_tcp_base_port,
                                                 CFG_PORT_ARQ_BASE, "1..65534",
                                                 ini_path);

    cfg->broadcast_tcp_port = (int) cfg_read_port(ini, CFG_KEY_BROADCAST_TCP_PORT,
                                                  cfg->broadcast_tcp_port,
                                                  CFG_PORT_BROADCAST, "1..65535",
                                                  ini_path);

    s = iniparser_getstring(ini, CFG_KEY_CALLSIGN, NULL);
    if (s) {
        strncpy(cfg->callsign, s, sizeof(cfg->callsign) - 1);
        cfg->callsign[sizeof(cfg->callsign) - 1] = '\0';
    }

    b = iniparser_getboolean(ini, CFG_KEY_VERBOSE, cfg->verbose ? 1 : 0);
    cfg->verbose = (bool) b;

    b = iniparser_getboolean(ini, CFG_KEY_TRACE, cfg->trace ? 1 : 0);
    cfg->trace = (bool) b;
    if (cfg->trace)
        cfg->verbose = true;   /* trace implies verbose */

    b = iniparser_getboolean(ini, CFG_KEY_LOG_UTC, cfg->log_utc ? 1 : 0);
    cfg->log_utc = (bool) b;

    if (cfg_get_int(ini, CFG_KEY_LOG_MAX_MB, &i, ini_path) &&
        i >= 0 && i <= CFG_LOG_MAX_MB_MAX)
        cfg->log_max_mb = i;

    b = iniparser_getboolean(ini, CFG_KEY_LOG_DAILY, cfg->log_daily ? 1 : 0);
    cfg->log_daily = (bool) b;

    if (cfg_get_int(ini, CFG_KEY_LOG_KEEP_DAYS, &i, ini_path) &&
        i >= 0 && i <= CFG_LOG_KEEP_DAYS_MAX)
        cfg->log_keep_days = i;

    if (cfg_get_int(ini, CFG_KEY_FREEDV_VERBOSITY, &i, ini_path) &&
        i >= 0 && i <= 3)
        cfg->freedv_verbosity = i;

    if (cfg_get_int(ini, CFG_KEY_DISCONNECT_DRAIN_TIMEOUT_S, &i, ini_path) &&
        i > 0)
        cfg->disconnect_drain_timeout_s = i;

    if (cfg_get_int(ini, CFG_KEY_TNC_KEEPALIVE_S, &i, ini_path) &&
        i >= 5 && i <= 600)
        cfg->tnc_keepalive_s = i;

    if (cfg_get_int(ini, CFG_KEY_TNC_BUFFER_REPORT_MS, &i, ini_path) &&
        i >= 100 && i <= 10000)
        cfg->tnc_buffer_report_ms = i;

    if (cfg_get_int(ini, CFG_KEY_TNC_ABSORB_IDLE_DISCONNECT_S, &i, ini_path) &&
        (i == 0 || (i >= TNC_ABSORB_IDLE_DISCONNECT_S_MIN && i <= TNC_ABSORB_IDLE_DISCONNECT_S_MAX)))
        cfg->tnc_absorb_idle_disconnect_s = i;

    if (cfg_get_int(ini, CFG_KEY_ARQ_RETRY_STAGGER_MS, &i, ini_path) &&
        i >= 0 && i <= ARQ_RETRY_STAGGER_MS_MAX) cfg->retry_stagger_ms = i;

    if (cfg_get_int(ini, CFG_KEY_ARQ_SILENCE_FALLBACK_S, &i, ini_path) &&
        i >= ARQ_SILENCE_FALLBACK_S_MIN && i <= ARQ_SILENCE_FALLBACK_S_MAX)
        cfg->silence_fallback_s = i;

    if (cfg_get_int(ini, CFG_KEY_ARQ_CALL_MAX_S, &i, ini_path) &&
        i >= 0 && i <= ARQ_CALL_MAX_S_MAX)
        cfg->call_max_s = i;

    cfg->short_connect = (bool) iniparser_getboolean(ini, CFG_KEY_ARQ_SHORT_CONNECT,
                                                     cfg->short_connect ? 1 : 0);

    cfg->call_mfsk500 = (bool) iniparser_getboolean(ini, CFG_KEY_ARQ_CALL_MFSK500,
                                                    cfg->call_mfsk500 ? 1 : 0);
    cfg->call_scanning = (bool) iniparser_getboolean(ini, CFG_KEY_ARQ_CALL_SCANNING,
                                                     cfg->call_scanning ? 1 : 0);

    cfg->answer_bw500 = (bool) iniparser_getboolean(ini, CFG_KEY_ARQ_ANSWER_BW500,
                                                    cfg->answer_bw500 ? 1 : 0);
    cfg->rung7 = (bool) iniparser_getboolean(ini, CFG_KEY_ARQ_RUNG7, cfg->rung7 ? 1 : 0);
    cfg->steady_climb = (bool) iniparser_getboolean(ini, CFG_KEY_ARQ_STEADY_CLIMB, cfg->steady_climb ? 1 : 0);
    cfg->deaf_mfsk_keep = (bool) iniparser_getboolean(ini, CFG_KEY_ARQ_DEAF_MFSK_KEEP,
                                                      cfg->deaf_mfsk_keep ? 1 : 0);

    cfg->mfsk_tx_only = (bool) iniparser_getboolean(ini, CFG_KEY_ARQ_MFSK_TX_ONLY,
                                                    cfg->mfsk_tx_only ? 1 : 0);

    if (cfg_get_int(ini, CFG_KEY_ARQ_MAX_KEYDOWN_S, &i, ini_path) &&
        (i == 0 || (i >= 5 && i <= 30))) cfg->max_keydown_s = i;
    /* Refused, not read as the default: an operator who wrote "always_on"
     * wrong must not quietly get a station that never identifies. */
    s = iniparser_getstring(ini, CFG_KEY_ARQ_STATION_ID, NULL);
    if (s) {
        if (strcasecmp(s, "disabled") && strcasecmp(s, "allow") && strcasecmp(s, "always_on")) {
            fprintf(stderr, "cfg_read: invalid [arq] station_id '%s' "
                    "(use disabled, allow or always_on)\n", s);
            return false;
        }
        snprintf(cfg->station_id, sizeof(cfg->station_id), "%s", s);
    }

    cfg->busy_detect = (bool) iniparser_getboolean(ini, CFG_KEY_BUSY_DETECT,
                                                   cfg->busy_detect ? 1 : 0);

    if (cfg_get_int(ini, CFG_KEY_BUSY_THRESHOLD_DB, &i, ini_path) &&
        i >= CFG_BUSY_THRESHOLD_DB_MIN && i <= CFG_BUSY_THRESHOLD_DB_MAX)
        cfg->busy_threshold_db = i;

    if (cfg_get_int(ini, CFG_KEY_BUSY_HYSTERESIS_DB, &i, ini_path) &&
        i >= CFG_BUSY_HYSTERESIS_DB_MIN && i <= CFG_BUSY_HYSTERESIS_DB_MAX)
        cfg->busy_hysteresis_db = i;

    if (cfg_get_int(ini, CFG_KEY_BUSY_ON_DEBOUNCE_MS, &i, ini_path) &&
        i >= CFG_BUSY_ON_DEBOUNCE_MS_MIN && i <= CFG_BUSY_ON_DEBOUNCE_MS_MAX)
        cfg->busy_on_debounce_ms = i;

    if (cfg_get_int(ini, CFG_KEY_BUSY_HANG_MS, &i, ini_path) &&
        i >= CFG_BUSY_HANG_MS_MIN && i <= CFG_BUSY_HANG_MS_MAX)
        cfg->busy_hang_ms = i;

    if (!cfg_busy_release_ok(cfg->busy_threshold_db, cfg->busy_hysteresis_db))
        fprintf(stderr, "cfg_read: busy_threshold_db %d less busy_hysteresis_db %d "
                "releases BUSY at %d dB over the noise floor, under %d: on plain "
                "noise BUSY may never clear\n", cfg->busy_threshold_db,
                cfg->busy_hysteresis_db,
                cfg->busy_threshold_db - cfg->busy_hysteresis_db,
                CFG_BUSY_RELEASE_DB_MIN);

    cfg->busy_reseed_on_hop = (bool) iniparser_getboolean(ini, CFG_KEY_BUSY_RESEED_ON_HOP,
                                                          cfg->busy_reseed_on_hop ? 1 : 0);

    double d = iniparser_getdouble(ini, CFG_KEY_TX_GAIN_DB, (double)cfg->tx_gain_db);
    if (!isfinite(d)) d = 0.0;  /* malformed/non-finite INI value -> default */
    if (d < -20.0) d = -20.0;
    if (d >  20.0) d =  20.0;
    cfg->tx_gain_db = (float)d;

    if (cfg_get_int(ini, CFG_KEY_TX_DELAY_MS, &i, ini_path) &&
        i >= 0 && i <= 2000) cfg->tx_delay_ms = i;
    cfg->pulse_keepalive = (bool) iniparser_getboolean(ini, CFG_KEY_PULSE_KEEPALIVE,
                                                       cfg->pulse_keepalive ? 1 : 0);
    cfg->rx_notch = (bool) iniparser_getboolean(ini, CFG_KEY_RX_NOTCH,
                                                cfg->rx_notch ? 1 : 0);
    cfg->rx_blanker = (bool) iniparser_getboolean(ini, CFG_KEY_RX_BLANKER,
                                                  cfg->rx_blanker ? 1 : 0);
    cfg->rx_early_stop = (bool) iniparser_getboolean(ini, CFG_KEY_RX_EARLY_STOP,
                                                     cfg->rx_early_stop ? 1 : 0);
    cfg->rx_acq_fold = (bool) iniparser_getboolean(ini, CFG_KEY_RX_ACQ_FOLD,
                                                   cfg->rx_acq_fold ? 1 : 0);

    if (cfg_get_int(ini, CFG_KEY_RT_PRIORITY, &i, ini_path) &&
        i >= 0 && i <= 99) cfg->rt_priority = i;

    cfg->store_enabled = (bool) iniparser_getboolean(ini, CFG_KEY_STORE_ENABLED,
                                                     cfg->store_enabled ? 1 : 0);

    s = iniparser_getstring(ini, CFG_KEY_STORE_PATH, NULL);
    if (s) {
        strncpy(cfg->store_path, s, sizeof(cfg->store_path) - 1);
        cfg->store_path[sizeof(cfg->store_path) - 1] = '\0';
    }

    if (cfg_get_int(ini, CFG_KEY_STORE_MAX_MESSAGES, &i, ini_path) &&
        i >= 1 && i <= 10000) cfg->store_max_messages = i;

    cfg->beacon_enabled = (bool) iniparser_getboolean(ini, CFG_KEY_BEACON_ENABLE,
                                                      cfg->beacon_enabled ? 1 : 0);
    /* The floor is enforced, not refused: a shorter interval sends at the
     * floor (discussion #553: "the minimum should be locked"). */
    i = cfg->beacon_interval_s;
    (void) cfg_get_int(ini, CFG_KEY_BEACON_INTERVAL_S, &i, ini_path);
    if (i < CFG_BEACON_INTERVAL_MIN_S) {
        fprintf(stderr, "cfg_read: [beacon] interval_s %d is below the floor: %d\n",
                i, CFG_BEACON_INTERVAL_MIN_S);
        i = CFG_BEACON_INTERVAL_MIN_S;
    }
    if (i > CFG_BEACON_INTERVAL_MAX_S)
        i = CFG_BEACON_INTERVAL_MAX_S;
    cfg->beacon_interval_s = i;
    s = iniparser_getstring(ini, CFG_KEY_BEACON_GRID, NULL);
    if (s) {
        if (strlen(s) == 4 || strlen(s) == 6 || s[0] == '\0')
            snprintf(cfg->beacon_grid, sizeof(cfg->beacon_grid), "%s", s);
        else
            fprintf(stderr, "cfg_read: [beacon] grid '%s' ignored (4 or 6 characters)\n", s);
    }
    if (cfg_get_int(ini, CFG_KEY_BEACON_FREQUENCY_HZ, &i, ini_path) &&
        i >= 0 && i <= 2000000000) cfg->beacon_frequency_hz = (uint32_t) i;
    s = iniparser_getstring(ini, CFG_KEY_BEACON_SERVICES, NULL);
    if (s)
        snprintf(cfg->beacon_services, sizeof(cfg->beacon_services), "%s", s);

    if (cfg_get_int(ini, CFG_KEY_HL2_FREQUENCY_HZ, &i, ini_path) &&
        i >= 0 && i <= 60000000) cfg->hl2_frequency_hz = (uint32_t) i;

    if (cfg_get_int(ini, CFG_KEY_HL2_RX_GAIN_DB, &i, ini_path) &&
        i >= -12 && i <= 48) cfg->hl2_rx_gain_db = i;

    if (cfg_get_int(ini, CFG_KEY_HL2_TX_DRIVE, &i, ini_path) &&
        i >= 0 && i <= 255) cfg->hl2_tx_drive = i;

    cfg->hl2_pa = (bool) iniparser_getboolean(ini, CFG_KEY_HL2_PA, cfg->hl2_pa ? 1 : 0);

    cfg->div_enabled = (bool) iniparser_getboolean(ini, CFG_KEY_DIV_ENABLED,
                                                   cfg->div_enabled ? 1 : 0);
    if (cfg_get_int(ini, CFG_KEY_DIV_UDP_PORT, &i, ini_path) &&
        i >= 1 && i <= 65535) cfg->div_udp_port = i;
    s = iniparser_getstring(ini, CFG_KEY_DIV_UDP_BIND, NULL);
    if (s) {
        strncpy(cfg->div_udp_bind, s, sizeof(cfg->div_udp_bind) - 1);
        cfg->div_udp_bind[sizeof(cfg->div_udp_bind) - 1] = '\0';
    }
    if (cfg_get_int(ini, CFG_KEY_DIV_RATE, &i, ini_path) &&
        i >= 8000 && i <= 384000) cfg->div_rate = i;
    if (cfg_get_int(ini, CFG_KEY_DIV_CHANNELS, &i, ini_path) &&
        (i == 1 || i == 2)) cfg->div_channels = i;
    if (cfg_get_int(ini, CFG_KEY_DIV_DELAY_MS, &i, ini_path) &&
        i >= 0 && i <= 5000) cfg->div_delay_ms = i;
    s = iniparser_getstring(ini, CFG_KEY_DIV_INPUT, NULL);
    if (s) {
        if (!strcmp(s, "udp") || !strcmp(s, "rtp"))
            snprintf(cfg->div_input, sizeof(cfg->div_input), "%s", s);
        else
            fprintf(stderr, "cfg_read: [diversity] input '%s' ignored (udp or rtp); keeping %s\n",
                    s, cfg->div_input);
    }
    s = iniparser_getstring(ini, CFG_KEY_DIV_RTP_GROUP, NULL);
    if (s) snprintf(cfg->div_rtp_group, sizeof(cfg->div_rtp_group), "%s", s);
    s = iniparser_getstring(ini, CFG_KEY_DIV_RTP_IFACE, NULL);
    if (s) snprintf(cfg->div_rtp_iface, sizeof(cfg->div_rtp_iface), "%s", s);
    if (cfg_get_int(ini, CFG_KEY_DIV_RTP_PORT, &i, ini_path) &&
        i >= 1 && i <= 65535) cfg->div_rtp_port = i;
    s = iniparser_getstring(ini, CFG_KEY_DIV_RTP_SSRC, NULL);
    if (s) {
        char *end;
        errno = 0;
        unsigned long v = strtoul(s, &end, 0);
        if (!errno && end != s && *end == '\0' && v <= 0xffffffffUL)
            cfg->div_rtp_ssrc = (uint32_t)v;
        else
            fprintf(stderr, "cfg_read: [diversity] rtp_ssrc '%s' ignored (0..4294967295)\n", s);
    }

    /* Payload compression (#506).  An unknown mode is refused, like crypto's:
     * a typo of "off" must not leave it on. */
    s = iniparser_getstring(ini, CFG_KEY_COMPRESSION_MODE, NULL);
    if (s) {
        if (strcmp(s, "off") && strcmp(s, "host")) {
            fprintf(stderr, "cfg_read: invalid [compression] mode '%s' "
                    "(use host or off)\n", s);
            return false;     /* the caller owns ini, as with [crypto] below */
        }
        snprintf(cfg->compression_mode, sizeof(cfg->compression_mode), "%s", s);
    }
    /* An unknown crypto mode is refused, never read as "off": a typo such as
     * "requierd" from an operator who meant to encrypt must not quietly give
     * them cleartext. */
    s = iniparser_getstring(ini, CFG_KEY_CRYPTO_MODE, NULL);
    if (s) {
        if (strcmp(s, "off") && strcmp(s, "optional") && strcmp(s, "required")) {
            fprintf(stderr, "cfg_read: invalid [crypto] mode '%s' "
                    "(use off, optional or required)\n", s);
            return false;
        }
        snprintf(cfg->crypto_mode, sizeof(cfg->crypto_mode), "%s", s);
    }
    s = iniparser_getstring(ini, CFG_KEY_CRYPTO_KEY_FILE, NULL);
    if (s && *s)
        snprintf(cfg->crypto_key_file, sizeof(cfg->crypto_key_file), "%s", s);
    s = iniparser_getstring(ini, CFG_KEY_CRYPTO_PEERS_DIR, NULL);
    if (s && *s)
        snprintf(cfg->crypto_peers_dir, sizeof(cfg->crypto_peers_dir), "%s", s);
    s = iniparser_getstring(ini, CFG_KEY_CRYPTO_BROADCAST_KEY_FILE, NULL);
    if (s && *s)
        snprintf(cfg->crypto_broadcast_key_file,
                 sizeof(cfg->crypto_broadcast_key_file), "%s", s);

    return true;
}

bool cfg_read(mercury_config *cfg, const char *ini_path)
{
    dictionary *ini = iniparser_load(ini_path);
    if (!ini) {
        fprintf(stderr, "cfg_read: cannot parse file: %s\n", ini_path);
        return false;
    }
    bool ok = cfg_read_dict(cfg, ini, ini_path);
    iniparser_freedict(ini);
    return ok;
}

/* Map an AUDIO_SUBSYSTEM_* constant back to a name string. */
const char *cfg_sound_system_name(int sys)
{
    switch (sys) {
    case AUDIO_SUBSYSTEM_ALSA:      return "alsa";
    case AUDIO_SUBSYSTEM_PULSE:     return "pulse";
    case AUDIO_SUBSYSTEM_DSOUND:    return "dsound";
    case AUDIO_SUBSYSTEM_WASAPI:    return "wasapi";
    case AUDIO_SUBSYSTEM_OSS:       return "oss";
    case AUDIO_SUBSYSTEM_COREAUDIO: return "coreaudio";
    case AUDIO_SUBSYSTEM_AAUDIO:    return "aaudio";
    case AUDIO_SUBSYSTEM_SHM:       return "shm";
    case AUDIO_SUBSYSTEM_NULL:      return "null";
    case AUDIO_SUBSYSTEM_FIFO:      return "fifo";
    case AUDIO_SUBSYSTEM_SOCK:      return "sock";
    case AUDIO_SUBSYSTEM_RTP:       return "rtp";
    case AUDIO_SUBSYSTEM_HL2:       return "hl2";
    default:                        return "auto";
    }
}

/* Map a capture-channel constant back to a name string. */
static const char *capture_channel_name(int ch)
{
    switch (ch) {
    case RIGHT:  return "right";
    case STEREO: return "stereo";
    default:     return "left";
    }
}

/* Escape \ and " in |in| so the result can be written inside a double-quoted
 * INI value and round-trip through iniparser's parse_quoted_value(). */
static void cfg_escape_str(char *out, size_t out_size, const char *in)
{
    size_t o = 0;
    for (const char *p = in; *p != '\0' && o + 2 < out_size; p++) {
        if (*p == '\\' || *p == '"')
            out[o++] = '\\';
        out[o++] = (char)*p;
    }
    out[o] = '\0';
}

bool cfg_write(const mercury_config *cfg, const char *ini_path)
{
    FILE *f = fopen(ini_path, "w");
    if (!f) {
        fprintf(stderr, "cfg_write: cannot open file for writing: %s\n", ini_path);
        return false;
    }

    // Worst-case escaped length: every byte in the source becomes two bytes.
    char escaped[2049];

    fprintf(f, "[main]\n");
    fprintf(f, "ui_enabled = %s\n",      cfg->ui_enabled ? "true" : "false");
    fprintf(f, "ui_port = %d\n",          cfg->ui_port);
    cfg_escape_str(escaped, sizeof(escaped), cfg->bind_address);
    fprintf(f, "bind_address = \"%s\"\n", escaped);
    fprintf(f, "ui_protocol = %s\n",      cfg->tls_enabled ? "wss" : "ws");
    fprintf(f, "ui_tls_cert = %s\n",      cfg->tls_cert);
    fprintf(f, "ui_tls_key = %s\n",       cfg->tls_key);
    fprintf(f, "waterfall_enabled = %s\n", cfg->waterfall_enabled ? "true" : "false");
    cfg_escape_str(escaped, sizeof(escaped), cfg->input_device);
    fprintf(f, "input_device = \"%s\"\n",  escaped);

    cfg_escape_str(escaped, sizeof(escaped), cfg->output_device);
    fprintf(f, "output_device = \"%s\"\n", escaped);

    /* Written only when known: a config without them reads as before. */
    if (cfg->input_device_name[0]) {
        cfg_escape_str(escaped, sizeof(escaped), cfg->input_device_name);
        fprintf(f, "input_device_name = \"%s\"\n", escaped);
    }
    if (cfg->output_device_name[0]) {
        cfg_escape_str(escaped, sizeof(escaped), cfg->output_device_name);
        fprintf(f, "output_device_name = \"%s\"\n", escaped);
    }

    fprintf(f, "capture_channel = %s\n",  capture_channel_name(cfg->capture_channel));
    fprintf(f, "sound_system = %s\n",     cfg_sound_system_name(cfg->sound_system));
    fprintf(f, "arq_tcp_base_port = %d\n", cfg->arq_tcp_base_port);
    fprintf(f, "broadcast_tcp_port = %d\n", cfg->broadcast_tcp_port);
    cfg_escape_str(escaped, sizeof(escaped), cfg->callsign);
    fprintf(f, "callsign = \"%s\"\n", escaped);
    fprintf(f, "verbose = %s\n",           cfg->verbose ? "true" : "false");
    fprintf(f, "trace = %s\n",             cfg->trace ? "true" : "false");
    fprintf(f, "log_utc = %s\n",           cfg->log_utc ? "true" : "false");
    fprintf(f, "log_max_mb = %d\n",        cfg->log_max_mb);
    fprintf(f, "log_daily = %s\n",         cfg->log_daily ? "true" : "false");
    fprintf(f, "log_keep_days = %d\n",     cfg->log_keep_days);
    fprintf(f, "freedv_verbosity = %d\n",  cfg->freedv_verbosity);
    fprintf(f, "\n[ptt]\n");
    fprintf(f, "method = %s\n", cfg_ptt_method_name(cfg->ptt.method));
    cfg_escape_str(escaped, sizeof(escaped), cfg->ptt.device);
    fprintf(f, "device = \"%s\"\n", escaped);
    fprintf(f, "line = %s\n", cfg_ptt_line_name(cfg->ptt.serial_line));
    fprintf(f, "invert = %s\n",
            cfg_ptt_invert_name(cfg->ptt.serial_invert_rts,
                                cfg->ptt.serial_invert_dtr));
    fprintf(f, "cm108_gpio = %d\n", cfg->ptt.cm108_gpio);
    cfg_escape_str(escaped, sizeof(escaped), cfg->ptt.gpio_chip);
    fprintf(f, "gpio_chip = \"%s\"\n", escaped);
    fprintf(f, "gpio_line = %u\n", cfg->ptt.gpio_line);
    fprintf(f, "gpio_invert = %s\n", cfg->ptt.gpio_invert ? "true" : "false");
    fprintf(f, "hamlib_model = %d\n", cfg->ptt.hamlib_model);
    fprintf(f, "hamlib_serial_speed = %d\n", cfg->ptt.hamlib_serial_speed);
    cfg_escape_str(escaped, sizeof(escaped), cfg->ptt.hamlib_conf);
    fprintf(f, "hamlib_conf = \"%s\"\n", escaped);
    fprintf(f, "hamlib_log_level = %d\n", cfg->ptt.hamlib_log_level);

    fprintf(f, "\n[arq]\n");
    fprintf(f, "disconnect_drain_timeout_s = %d\n", cfg->disconnect_drain_timeout_s);
    fprintf(f, "retry_stagger_ms = %d\n", cfg->retry_stagger_ms);
    fprintf(f, "silence_fallback_s = %d\n", cfg->silence_fallback_s);
    fprintf(f, "call_max_s = %d\n", cfg->call_max_s);
    fprintf(f, "call_mfsk500 = %s\n", cfg->call_mfsk500 ? "true" : "false");
    fprintf(f, "call_scanning = %s\n", cfg->call_scanning ? "true" : "false");
    fprintf(f, "short_connect = %s\n", cfg->short_connect ? "true" : "false");
    fprintf(f, "answer_bw500 = %s\n", cfg->answer_bw500 ? "true" : "false");
    fprintf(f, "rung7 = %s\n", cfg->rung7 ? "true" : "false");
    fprintf(f, "steady_climb = %s\n", cfg->steady_climb ? "true" : "false");
    fprintf(f, "deaf_mfsk_keep = %s\n", cfg->deaf_mfsk_keep ? "true" : "false");
    fprintf(f, "mfsk_tx_only = %s\n", cfg->mfsk_tx_only ? "true" : "false");
    fprintf(f, "max_keydown_s = %d\n", cfg->max_keydown_s);
    fprintf(f, "station_id = %s\n", cfg->station_id);

    fprintf(f, "\n[channel]\n");
    fprintf(f, "busy_detect = %s\n", cfg->busy_detect ? "true" : "false");
    fprintf(f, "busy_threshold_db = %d\n", cfg->busy_threshold_db);
    fprintf(f, "busy_hysteresis_db = %d\n", cfg->busy_hysteresis_db);
    fprintf(f, "busy_on_debounce_ms = %d\n", cfg->busy_on_debounce_ms);
    fprintf(f, "busy_hang_ms = %d\n", cfg->busy_hang_ms);
    fprintf(f, "busy_reseed_on_hop = %s\n", cfg->busy_reseed_on_hop ? "true" : "false");

    fprintf(f, "\n[audio]\n");
    fprintf(f, "tx_gain_db = %.2f\n", cfg->tx_gain_db);
    fprintf(f, "tx_delay_ms = %d\n", cfg->tx_delay_ms);
    fprintf(f, "pulse_keepalive = %s\n", cfg->pulse_keepalive ? "true" : "false");
    fprintf(f, "rx_notch = %s\n", cfg->rx_notch ? "true" : "false");
    fprintf(f, "rx_blanker = %s\n", cfg->rx_blanker ? "true" : "false");
    fprintf(f, "rx_early_stop = %s\n", cfg->rx_early_stop ? "true" : "false");
    fprintf(f, "rx_acq_fold = %s\n", cfg->rx_acq_fold ? "true" : "false");
    fprintf(f, "rt_priority = %d\n", cfg->rt_priority);

    fprintf(f, "\n[tnc]\n");
    fprintf(f, "keepalive_s = %d\n", cfg->tnc_keepalive_s);
    fprintf(f, "buffer_report_ms = %d\n", cfg->tnc_buffer_report_ms);
    fprintf(f, "absorb_idle_disconnect_s = %d\n", cfg->tnc_absorb_idle_disconnect_s);

    fprintf(f, "\n[store]\n");
    fprintf(f, "enabled = %s\n", cfg->store_enabled ? "true" : "false");
    cfg_escape_str(escaped, sizeof(escaped), cfg->store_path);
    fprintf(f, "path = \"%s\"\n", escaped);
    fprintf(f, "max_messages = %d\n", cfg->store_max_messages);

    fprintf(f, "\n[beacon]\n");
    fprintf(f, "enable = %s\n", cfg->beacon_enabled ? "true" : "false");
    fprintf(f, "interval_s = %d\n", cfg->beacon_interval_s);
    fprintf(f, "grid = %s\n", cfg->beacon_grid);
    fprintf(f, "frequency_hz = %u\n", (unsigned) cfg->beacon_frequency_hz);
    fprintf(f, "services = %s\n", cfg->beacon_services);

    fprintf(f, "\n[hl2]\n");
    fprintf(f, "frequency_hz = %u\n", (unsigned) cfg->hl2_frequency_hz);
    fprintf(f, "rx_gain_db = %d\n", cfg->hl2_rx_gain_db);
    fprintf(f, "tx_drive = %d\n", cfg->hl2_tx_drive);
    fprintf(f, "pa = %s\n", cfg->hl2_pa ? "true" : "false");

    fprintf(f, "\n[diversity]\n");
    fprintf(f, "enabled = %s\n", cfg->div_enabled ? "true" : "false");
    fprintf(f, "udp_port = %d\n", cfg->div_udp_port);
    cfg_escape_str(escaped, sizeof(escaped), cfg->div_udp_bind);
    fprintf(f, "udp_bind = \"%s\"\n", escaped);
    fprintf(f, "sample_rate = %d\n", cfg->div_rate);
    fprintf(f, "channels = %d\n", cfg->div_channels);
    fprintf(f, "delay_ms = %d\n", cfg->div_delay_ms);
    fprintf(f, "input = %s\n", cfg->div_input);
    cfg_escape_str(escaped, sizeof(escaped), cfg->div_rtp_group);
    fprintf(f, "rtp_group = \"%s\"\n", escaped);
    cfg_escape_str(escaped, sizeof(escaped), cfg->div_rtp_iface);
    fprintf(f, "rtp_iface = \"%s\"\n", escaped);
    fprintf(f, "rtp_port = %d\n", cfg->div_rtp_port);
    fprintf(f, "rtp_ssrc = %u\n", (unsigned) cfg->div_rtp_ssrc);

    fprintf(f, "\n[compression]\n");
    fprintf(f, "mode = %s\n", cfg->compression_mode);

    fprintf(f, "\n[crypto]\n");
    fprintf(f, "mode = %s\n", cfg->crypto_mode);
    fprintf(f, "key_file = %s\n", cfg->crypto_key_file);
    fprintf(f, "peers_dir = %s\n", cfg->crypto_peers_dir);
    fprintf(f, "broadcast_key_file = %s\n", cfg->crypto_broadcast_key_file);

    /* fopen succeeding is not the file being written: a full disk fails the
     * buffered writes, seen by ferror or by the flush in fclose.  Callers
     * tell the operator "saved" on true, so report it. */
    bool write_failed = ferror(f) != 0;
    if (fclose(f) != 0 || write_failed) {
        fprintf(stderr, "cfg_write: write to %s failed\n", ini_path);
        return false;
    }
    return true;
}

bool cfg_write_template(const char *ini_path)
{
    if (!ini_path || !ini_path[0] || access(ini_path, F_OK) == 0)
        return false;

    /* Every key cfg_write knows, at its default: the template lists them all
     * and can never fall out of step with the code. */
    char tmp[1100];
    if (snprintf(tmp, sizeof(tmp), "%s.tmp", ini_path) >= (int)sizeof(tmp))
        return false;
    mercury_config def;
    cfg_set_defaults(&def);
    if (!cfg_write(&def, tmp)) {
        remove(tmp);
        return false;
    }

    /* O_EXCL, not the access() above, is what keeps "never replaces a file":
     * two UIs starting at once, or a file made since, and the later one
     * fails here instead of truncating (and, on error, removing) it. */
    FILE *in = fopen(tmp, "r");
    int fd = in ? open(ini_path, O_WRONLY | O_CREAT | O_EXCL, 0644) : -1;
    FILE *out = fd >= 0 ? fdopen(fd, "w") : NULL;
    if (!out) {
        if (fd >= 0) {
            close(fd);
            remove(ini_path);
        }
        if (in) fclose(in);
        remove(tmp);
        return false;
    }
    fputs("; Mercury configuration, created by the Mercury UI on its first start.\n"
          ";\n"
          "; Every setting below is commented out, at its built-in default: Mercury\n"
          "; keeps using the defaults of the version you run.  To change one, remove\n"
          "; the ';' in front of it and edit the value.  Settings changed in the UI\n"
          "; are saved here too; the UI then writes every setting, with its value.\n"
          "; mercury.ini.example, in the documentation and at\n"
          "; https://github.com/Rhizomatica/mercury, explains each one.\n", out);
    char line[4200];
    while (fgets(line, sizeof(line), in)) {
        /* Sections stay as they are; a key = value line gets a ';'. */
        bool key = line[0] != '[' && line[0] != ';' && line[0] != '#' &&
                   line[0] != '\n' && line[0] != '\r';
        if (key) fputs("; ", out);
        fputs(line, out);
    }
    bool failed = ferror(in) != 0 || ferror(out) != 0;
    fclose(in);
    remove(tmp);
    if (fclose(out) != 0 || failed) {
        fprintf(stderr, "cfg_write_template: write to %s failed\n", ini_path);
        remove(ini_path);
        return false;
    }
    return true;
}

/* ---- the startup dump ---------------------------------------------------- */

/* Every key cfg_read looks up, one row: the header's CFG_KEY_* by name, the
 * mercury_config member it sets, how that value prints, and how the file's
 * own text is spelled the same way.  The dump tells two configs apart on a
 * key by comparing what they print, so a key that sets two members
 * (ptt.invert) or lands on another key's member (the legacy radio_model,
 * which selects the PTT method) is still one row.  A new CFG_KEY_* gets a
 * row here too; test_config_known_keys_cover_the_header fails until it does. */
#define CFG_KEY_TABLE(X) \
    X(UI_ENABLED,          ui_enabled,              CFG_BOOL,    CFG_AS_BOOL) \
    X(UI_PORT,             ui_port,                 CFG_INT,     CFG_AS_INT) \
    X(BIND_ADDRESS,        bind_address,            CFG_STR,     CFG_AS_WRITTEN) \
    X(UI_PROTOCOL,         tls_enabled,             CFG_PROTO,   CFG_AS_NAME) \
    X(UI_TLS_CERT,         tls_cert,                CFG_STR,     CFG_AS_WRITTEN) \
    X(UI_TLS_KEY,          tls_key,                 CFG_STR,     CFG_AS_WRITTEN) \
    X(WATERFALL_ENABLED,   waterfall_enabled,       CFG_BOOL,    CFG_AS_BOOL) \
    X(RADIO_MODEL,         ptt.method,              CFG_METHOD,  CFG_AS_WRITTEN) \
    X(RADIO_DEVICE,        ptt.device,              CFG_STR,     CFG_AS_WRITTEN) \
    X(INPUT_DEVICE,        input_device,            CFG_STR,     CFG_AS_WRITTEN) \
    X(OUTPUT_DEVICE,       output_device,           CFG_STR,     CFG_AS_WRITTEN) \
    X(INPUT_DEVICE_NAME,   input_device_name,       CFG_STR,     CFG_AS_WRITTEN) \
    X(OUTPUT_DEVICE_NAME,  output_device_name,      CFG_STR,     CFG_AS_WRITTEN) \
    X(CAPTURE_CHANNEL,     capture_channel,         CFG_CHANNEL, CFG_AS_NAME) \
    X(SOUND_SYSTEM,        sound_system,            CFG_SOUND,   CFG_AS_NAME) \
    X(ARQ_TCP_BASE_PORT,   arq_tcp_base_port,       CFG_INT,     CFG_AS_INT) \
    X(BROADCAST_TCP_PORT,  broadcast_tcp_port,      CFG_INT,     CFG_AS_INT) \
    X(CALLSIGN,            callsign,                CFG_STR,     CFG_AS_WRITTEN) \
    X(VERBOSE,             verbose,                 CFG_BOOL,    CFG_AS_BOOL) \
    X(TRACE,               trace,                   CFG_BOOL,    CFG_AS_BOOL) \
    X(LOG_UTC,             log_utc,                 CFG_BOOL,    CFG_AS_BOOL) \
    X(LOG_MAX_MB,          log_max_mb,              CFG_INT,     CFG_AS_INT) \
    X(LOG_DAILY,           log_daily,               CFG_BOOL,    CFG_AS_BOOL) \
    X(LOG_KEEP_DAYS,       log_keep_days,           CFG_INT,     CFG_AS_INT) \
    X(FREEDV_VERBOSITY,    freedv_verbosity,        CFG_INT,     CFG_AS_INT) \
    X(HAMLIB_LOG_LEVEL,    ptt.hamlib_log_level,    CFG_INT,     CFG_AS_INT) \
    X(RADIO_SERIAL_SPEED,  ptt.hamlib_serial_speed, CFG_INT,     CFG_AS_INT) \
    X(PTT_METHOD,          ptt.method,              CFG_METHOD,  CFG_AS_NAME) \
    X(PTT_DEVICE,          ptt.device,              CFG_STR,     CFG_AS_WRITTEN) \
    X(PTT_LINE,            ptt.serial_line,         CFG_LINE,    CFG_AS_NAME) \
    X(PTT_INVERT,          ptt,                     CFG_INVERT,  CFG_AS_NAME) \
    X(PTT_CM108_GPIO,      ptt.cm108_gpio,          CFG_INT,     CFG_AS_INT) \
    X(PTT_GPIO_CHIP,       ptt.gpio_chip,           CFG_STR,     CFG_AS_WRITTEN) \
    X(PTT_GPIO_LINE,       ptt.gpio_line,           CFG_INT,     CFG_AS_INT) \
    X(PTT_GPIO_INVERT,     ptt.gpio_invert,         CFG_BOOL,    CFG_AS_BOOL) \
    X(PTT_HAMLIB_MODEL,    ptt.hamlib_model,        CFG_INT,     CFG_AS_INT) \
    X(PTT_HAMLIB_SPEED,    ptt.hamlib_serial_speed, CFG_INT,     CFG_AS_INT) \
    X(PTT_HAMLIB_CONF,     ptt.hamlib_conf,         CFG_STR,     CFG_AS_WRITTEN) \
    X(PTT_HAMLIB_LOG,      ptt.hamlib_log_level,    CFG_INT,     CFG_AS_INT) \
    X(DISCONNECT_DRAIN_TIMEOUT_S, disconnect_drain_timeout_s, CFG_INT, CFG_AS_INT) \
    X(TX_GAIN_DB,          tx_gain_db,              CFG_DBL,     CFG_AS_DBL) \
    X(TX_DELAY_MS,         tx_delay_ms,             CFG_INT,     CFG_AS_INT) \
    X(PULSE_KEEPALIVE,     pulse_keepalive,         CFG_BOOL,    CFG_AS_BOOL) \
    X(RX_NOTCH,            rx_notch,                CFG_BOOL,    CFG_AS_BOOL) \
    X(RX_BLANKER,          rx_blanker,              CFG_BOOL,    CFG_AS_BOOL) \
    X(RX_EARLY_STOP,       rx_early_stop,           CFG_BOOL,    CFG_AS_BOOL) \
    X(RX_ACQ_FOLD,         rx_acq_fold,             CFG_BOOL,    CFG_AS_BOOL) \
    X(RT_PRIORITY,         rt_priority,             CFG_INT,     CFG_AS_INT) \
    X(TNC_KEEPALIVE_S,     tnc_keepalive_s,         CFG_INT,     CFG_AS_INT) \
    X(TNC_BUFFER_REPORT_MS, tnc_buffer_report_ms,   CFG_INT,     CFG_AS_INT) \
    X(TNC_ABSORB_IDLE_DISCONNECT_S, tnc_absorb_idle_disconnect_s, CFG_INT, CFG_AS_INT) \
    X(ARQ_RETRY_STAGGER_MS, retry_stagger_ms,       CFG_INT,     CFG_AS_INT) \
    X(ARQ_SILENCE_FALLBACK_S, silence_fallback_s,   CFG_INT,     CFG_AS_INT) \
    X(ARQ_CALL_MAX_S,      call_max_s,              CFG_INT,     CFG_AS_INT) \
    X(ARQ_CALL_MFSK500,    call_mfsk500,            CFG_BOOL,    CFG_AS_BOOL) \
    X(ARQ_SHORT_CONNECT,   short_connect,           CFG_BOOL,    CFG_AS_BOOL) \
    X(ARQ_CALL_SCANNING,   call_scanning,           CFG_BOOL,    CFG_AS_BOOL) \
    X(ARQ_ANSWER_BW500,    answer_bw500,            CFG_BOOL,    CFG_AS_BOOL) \
    X(ARQ_RUNG7,           rung7,                   CFG_BOOL,    CFG_AS_BOOL) \
    X(ARQ_STEADY_CLIMB,    steady_climb,            CFG_BOOL,    CFG_AS_BOOL) \
    X(ARQ_DEAF_MFSK_KEEP,  deaf_mfsk_keep,          CFG_BOOL,    CFG_AS_BOOL) \
    X(ARQ_MFSK_TX_ONLY,    mfsk_tx_only,            CFG_BOOL,    CFG_AS_BOOL) \
    X(ARQ_MAX_KEYDOWN_S,   max_keydown_s,           CFG_INT,     CFG_AS_INT) \
    X(ARQ_STATION_ID,      station_id,              CFG_STR,     CFG_AS_WRITTEN) \
    X(BUSY_DETECT,         busy_detect,             CFG_BOOL,    CFG_AS_BOOL) \
    X(BUSY_THRESHOLD_DB,   busy_threshold_db,       CFG_INT,     CFG_AS_INT) \
    X(BUSY_HYSTERESIS_DB,  busy_hysteresis_db,      CFG_INT,     CFG_AS_INT) \
    X(BUSY_ON_DEBOUNCE_MS, busy_on_debounce_ms,     CFG_INT,     CFG_AS_INT) \
    X(BUSY_HANG_MS,        busy_hang_ms,            CFG_INT,     CFG_AS_INT) \
    X(BUSY_RESEED_ON_HOP,  busy_reseed_on_hop,      CFG_BOOL,    CFG_AS_BOOL) \
    X(STORE_ENABLED,       store_enabled,           CFG_BOOL,    CFG_AS_BOOL) \
    X(STORE_PATH,          store_path,              CFG_STR,     CFG_AS_WRITTEN) \
    X(STORE_MAX_MESSAGES,  store_max_messages,      CFG_INT,     CFG_AS_INT) \
    X(BEACON_ENABLE,       beacon_enabled,          CFG_BOOL,    CFG_AS_BOOL) \
    X(BEACON_INTERVAL_S,   beacon_interval_s,       CFG_INT,     CFG_AS_INT) \
    X(BEACON_GRID,         beacon_grid,             CFG_STR,     CFG_AS_WRITTEN) \
    X(BEACON_FREQUENCY_HZ, beacon_frequency_hz,     CFG_INT,     CFG_AS_INT) \
    X(BEACON_SERVICES,     beacon_services,         CFG_STR,     CFG_AS_WRITTEN) \
    X(HL2_FREQUENCY_HZ,    hl2_frequency_hz,        CFG_INT,     CFG_AS_INT) \
    X(HL2_RX_GAIN_DB,      hl2_rx_gain_db,          CFG_INT,     CFG_AS_INT) \
    X(HL2_TX_DRIVE,        hl2_tx_drive,            CFG_INT,     CFG_AS_INT) \
    X(HL2_PA,              hl2_pa,                  CFG_BOOL,    CFG_AS_BOOL) \
    X(COMPRESSION_MODE,    compression_mode,        CFG_STR,     CFG_AS_WRITTEN) \
    X(CRYPTO_MODE,         crypto_mode,             CFG_STR,     CFG_AS_WRITTEN) \
    X(CRYPTO_KEY_FILE,     crypto_key_file,         CFG_STR,     CFG_AS_WRITTEN) \
    X(CRYPTO_PEERS_DIR,    crypto_peers_dir,        CFG_STR,     CFG_AS_WRITTEN) \
    X(CRYPTO_BROADCAST_KEY_FILE, crypto_broadcast_key_file, CFG_STR, CFG_AS_WRITTEN) \
    X(DIV_ENABLED,         div_enabled,             CFG_BOOL,    CFG_AS_BOOL) \
    X(DIV_UDP_PORT,        div_udp_port,            CFG_INT,     CFG_AS_INT) \
    X(DIV_UDP_BIND,        div_udp_bind,            CFG_STR,     CFG_AS_WRITTEN) \
    X(DIV_RATE,            div_rate,                CFG_INT,     CFG_AS_INT) \
    X(DIV_CHANNELS,        div_channels,            CFG_INT,     CFG_AS_INT) \
    X(DIV_DELAY_MS,        div_delay_ms,            CFG_INT,     CFG_AS_INT) \
    X(DIV_INPUT,           div_input,               CFG_STR,     CFG_AS_WRITTEN) \
    X(DIV_RTP_GROUP,       div_rtp_group,           CFG_STR,     CFG_AS_WRITTEN) \
    X(DIV_RTP_IFACE,       div_rtp_iface,           CFG_STR,     CFG_AS_WRITTEN) \
    X(DIV_RTP_PORT,        div_rtp_port,            CFG_INT,     CFG_AS_INT) \
    X(DIV_RTP_SSRC,        div_rtp_ssrc,            CFG_INT,     CFG_AS_INT)

/* How a key's value prints in a config (the text kinds), and how the file's
 * own text reads once cfg_read has converted it (the raw kinds).  A raw kind
 * is NULL for a key that needs no check: a string keeps what was written. */
#define CFG_BOOL(buf, cap, c, mem)    ((void)(buf), (void)(cap), ((c)->mem) ? "true" : "false")
#define CFG_INT(buf, cap, c, mem)     cfg_fmt_long(buf, cap, (long)((c)->mem))
#define CFG_DBL(buf, cap, c, mem)     cfg_fmt_double(buf, cap, (double)((c)->mem))
#define CFG_STR(buf, cap, c, mem)     ((void)(buf), (void)(cap), (c)->mem)
#define CFG_PROTO(buf, cap, c, mem)   ((void)(buf), (void)(cap), ((c)->mem) ? "wss" : "ws")
#define CFG_SOUND(buf, cap, c, mem)   ((void)(buf), (void)(cap), cfg_sound_system_name((c)->mem))
#define CFG_CHANNEL(buf, cap, c, mem) ((void)(buf), (void)(cap), capture_channel_name((c)->mem))
#define CFG_METHOD(buf, cap, c, mem)  ((void)(buf), (void)(cap), cfg_ptt_method_name((c)->mem))
#define CFG_LINE(buf, cap, c, mem)    ((void)(buf), (void)(cap), cfg_ptt_line_name((c)->mem))
#define CFG_INVERT(buf, cap, c, mem)  ((void)(buf), (void)(cap), \
                                       cfg_ptt_invert_name((c)->mem.serial_invert_rts, \
                                                           (c)->mem.serial_invert_dtr))

#define CFG_AS_WRITTEN(v, buf, cap)   NULL
#define CFG_AS_INT(v, buf, cap)       cfg_reads_as_long(v, buf, cap)
#define CFG_AS_DBL(v, buf, cap)       cfg_reads_as_double(v, buf, cap)
#define CFG_AS_BOOL(v, buf, cap)      ((void)(buf), (void)(cap), cfg_reads_as_bool(v))
#define CFG_AS_NAME(v, buf, cap)      ((void)(buf), (void)(cap), (v))

enum {
#define CFG_KEY_ID(sym, mem, kind, raw) CFG_KEY_ID_##sym,
    CFG_KEY_TABLE(CFG_KEY_ID)
    CFG_KEY_COUNT
};

static const char *const cfg_key_name[CFG_KEY_COUNT] = {
#define CFG_KEY_NAME(sym, mem, kind, raw) CFG_KEY_##sym,
    CFG_KEY_TABLE(CFG_KEY_NAME)
};

static const char *cfg_fmt_long(char *buf, size_t cap, long v)
{
    snprintf(buf, cap, "%ld", v);
    return buf;
}

static const char *cfg_fmt_double(char *buf, size_t cap, double v)
{
    snprintf(buf, cap, "%g", v);
    return buf;
}

/* The file's text for a number, converted the way cfg_read converts it, so it
 * can be compared with what was stored.  "?" when the parser does not read it
 * as written at all: that never equals a stored value. */
static const char *cfg_reads_as_long(const char *v, char *buf, size_t cap)
{
    char *end = NULL;
    long n = strtol(v, &end, 0);       /* iniparser_getlongint's conversion */
    if (end == v || *end != '\0')
        return "?";
    /* A leading 0 is octal to that conversion and 0x hex: ui_port = 010000
     * listens on 4096.  Read so, but not as written, so the dump says what
     * it reads as rather than letting the line pass for decimal. */
    const char *d = v + (*v == '+' || *v == '-');
    if (d[0] == '0' && d[1] != '\0') {
        snprintf(buf, cap, "%ld, not decimal", n);
        return buf;
    }
    return cfg_fmt_long(buf, cap, n);
}

static const char *cfg_reads_as_double(const char *v, char *buf, size_t cap)
{
    char *end = NULL;
    double d = strtod(v, &end);
    if (end == v || *end != '\0')
        return "?";
    return cfg_fmt_double(buf, cap, d);
}

/* iniparser_getboolean reads the first character only: y/Y/1/t/T is true,
 * n/N/0/f/F false, and any other text leaves the default.  So 1, yes and TRUE
 * are read as written, and "on" is not read at all. */
static const char *cfg_reads_as_bool(const char *v)
{
    switch (v[0]) {
    case 'y': case 'Y': case '1': case 't': case 'T': return "true";
    case 'n': case 'N': case '0': case 'f': case 'F': return "false";
    default: return "?";
    }
}

/* What |c| holds for key |id|, printed the way the file writes it. */
static const char *cfg_key_text(const mercury_config *c, int id, char *buf, size_t cap)
{
    switch (id) {
#define CFG_KEY_TEXT_CASE(sym, mem, kind, raw) \
    case CFG_KEY_ID_##sym: return kind(buf, cap, c, mem);
        CFG_KEY_TABLE(CFG_KEY_TEXT_CASE)
    default:
        return "";
    }
}

/* The file's text for key |id| as cfg_read reads it, or NULL for a key whose
 * text needs no check. */
static const char *cfg_key_raw(int id, const char *v, char *buf, size_t cap)
{
    switch (id) {
#define CFG_KEY_RAW_CASE(sym, mem, kind, raw) \
    case CFG_KEY_ID_##sym: return raw(v, buf, cap);
        CFG_KEY_TABLE(CFG_KEY_RAW_CASE)
    default:
        return NULL;
    }
}

static int cfg_key_lookup(const char *full)
{
    for (int id = 0; id < CFG_KEY_COUNT; id++)
        if (!strcmp(cfg_key_name[id], full))
            return id;
    return -1;
}

/* At most |max| characters of |s|: the dump's note follows the value, and
 * HERMES_LOG_MESSAGE_MAX would cut the note off a long one. */
static const char *cfg_clip(char *buf, size_t cap, const char *s, size_t max)
{
    if (strlen(s) <= max)
        snprintf(buf, cap, "%s", s);
    else
        snprintf(buf, cap, "%.*s...", (int)max, s);
    return buf;
}

/* Keys an older mercury.ini used for what a [ptt] key now sets: each shares
 * its row's member with that key, so a value set at startup is named once,
 * by the [ptt] key, unless the file wrote the old one (its line says it).
 * A row that lands on another row's member gets a pair here too:
 * test_config_dump_names_each_old_key_once checks each of the four. */
static const struct { int legacy, current; } cfg_key_aliases[] = {
    { CFG_KEY_ID_RADIO_MODEL,        CFG_KEY_ID_PTT_METHOD },
    { CFG_KEY_ID_RADIO_DEVICE,       CFG_KEY_ID_PTT_DEVICE },
    { CFG_KEY_ID_HAMLIB_LOG_LEVEL,   CFG_KEY_ID_PTT_HAMLIB_LOG },
    { CFG_KEY_ID_RADIO_SERIAL_SPEED, CFG_KEY_ID_PTT_HAMLIB_SPEED },
};
#define CFG_KEY_ALIASES ((int)(sizeof(cfg_key_aliases) / sizeof(cfg_key_aliases[0])))

/* A key the file does not write, whose value in use is not the one the file
 * leaves it at: a command-line flag (-p 2300 with no arq_tcp_base_port line),
 * or the UI, which always runs with its websocket on.  Logged, one line a
 * key, so "why is it on 2300" has an answer whichever side set it.  Each key
 * once: an old key is skipped for its [ptt] key, and that one when the file
 * wrote the old key.  Returns how many were logged. */
static int cfg_log_set_at_startup(const bool *present, const mercury_config *file_cfg,
                                  const mercury_config *eff)
{
    int set = 0;
    for (int id = 0; id < CFG_KEY_COUNT; id++) {
        if (present[id])
            continue;
        bool skip = false;
        for (int a = 0; a < CFG_KEY_ALIASES; a++)
            if (id == cfg_key_aliases[a].legacy ||
                (id == cfg_key_aliases[a].current && present[cfg_key_aliases[a].legacy]))
                skip = true;
        if (skip)
            continue;

        char fb[64], eb[64], shown[104], was[104];
        const char *file_text = cfg_key_text(file_cfg, id, fb, sizeof fb);
        const char *eff_text = cfg_key_text(eff, id, eb, sizeof eb);
        if (!strcmp(file_text, eff_text))
            continue;
        HLOGI("config", "%s = %s (not in the file: set at startup, else %s)",
              cfg_key_name[id],
              eff_text[0] ? cfg_clip(shown, sizeof shown, eff_text, 100) : "\"\"",
              file_text[0] ? cfg_clip(was, sizeof was, file_text, 100) : "\"\"");
        set++;
    }
    return set;
}

/* The startup dump: one line a key the file sets, and how that differs from
 * what the daemon runs with.  A tester's log is often all we get, and "why is
 * it on 18300" or "did my [crypto] section take" answers itself when the log
 * says what the file said, what cfg_read took of it, and what is in use.
 *   - a key whose value is the built-in default logs at DEBUG: a UI-saved
 *     file writes every key, and the handful that differ is what is read;
 *   - a key a command-line flag replaced after the file was read, and one
 *     cfg_read did not take as written (clamped, truncated, not a spelling it
 *     reads), logs at INFO with what is in use;
 *   - a key this version no longer reads, and one it never read (a typo, a
 *     key from another version, one with no [section] header above it), is
 *     named at WARN rather than left looking live;
 *   - after the file's keys, one the file does not write but startup set
 *     differently (a flag, the UI) is named as set at startup
 *     (cfg_log_set_at_startup) -- unless the file cannot be re-read, or no
 *     longer reads as it did: the warning says those are not named.
 * The values are the file's parsed text, not its raw text: iniparser
 * lowercases keys and drops quotes and inline comments. */
void cfg_log_settings(const char *ini_path, const mercury_config *cfg)
{
    mercury_config def, file_cfg;
    cfg_set_defaults(&def);
    file_cfg = def;
    bool present[CFG_KEY_COUNT] = { false };

    /* No file: nothing to dump but what startup set.  A run on the built-in
     * defaults alone adds no line -- the CLI has said why already; the dump
     * is not a second voice.  "Read", not "file": the engine sends this
     * path with no file and with one it cannot read, and the CLI's word for
     * the second is "Cannot read configuration". */
    if (!ini_path || !ini_path[0]) {
        if (!cfg)
            return;
        int set = cfg_log_set_at_startup(present, &file_cfg, cfg);
        if (set)
            HLOGI("config", "no configuration file read: %d setting%s set at startup",
                  set, set == 1 ? "" : "s");
        return;
    }

    dictionary *ini = iniparser_load(ini_path);
    if (!ini) {
        HLOGW("config", "settings: cannot re-read %s; what startup set over "
                        "it is not named", ini_path);
        return;
    }

    /* Three configs: the defaults; the file alone, which is what
     * mercury_cli_parse had before its flags; and what the daemon runs with.
     * A value is at its default, or was overridden, when it prints
     * differently in two of them. */
    bool parsed = cfg_read_dict(&file_cfg, ini, ini_path);
    /* No file-alone config then, so what startup set over the file is not
     * told apart: said here, rather than the lines going missing. */
    if (!parsed)
        HLOGW("config", "%s does not read as it did at startup: the lines "
                       "below are its text, unchecked; what startup set over "
                       "it is not named", ini_path);
    const mercury_config *eff = cfg ? cfg : &file_cfg;

    int n = 0, not_default = 0, unknown = 0;
    for (unsigned e = 0; e < ini->n; e++) {
        const char *full = ini->key[e];
        const char *v = ini->val[e];
        if (!full || !v)          /* a [section] header, not a setting */
            continue;

        char key[124], val[204];
        cfg_clip(key, sizeof key, full, 120);
        cfg_clip(val, sizeof val, v, 200);

        bool removed = false;
        for (int r = 0; r < CFG_REMOVED_KEYS; r++)
            if (!strcmp(cfg_removed_keys[r], full)) { removed = true; break; }
        if (removed) {
            HLOGW("config", "%s = %s (removed: ignored)", key, val);
            continue;
        }

        int id = cfg_key_lookup(full);
        if (id < 0) {
            unknown++;
            /* iniparser keeps a key written above the first [section] as
             * ":key": nothing reads it, and a missing header is the mistake
             * this line is for. */
            if (full[0] == ':')
                HLOGW("config", "%s = %s (unknown: no [section] header: not read)",
                      key + 1, val);
            else
                HLOGW("config", "%s = %s (unknown: not read)", key, val);
            continue;
        }
        n++;
        present[id] = true;

        char fb[64], eb[64], db[64], rb[64], shown[104], note[128];
        const char *file_text = cfg_key_text(&file_cfg, id, fb, sizeof fb);
        const char *eff_text = cfg_key_text(eff, id, eb, sizeof eb);
        const char *def_text = cfg_key_text(&def, id, db, sizeof db);
        const char *raw_text = cfg_key_raw(id, v, rb, sizeof rb);

        bool at_default = parsed && !strcmp(file_text, def_text);
        bool overridden = parsed && strcmp(file_text, eff_text) != 0;
        bool reads_otherwise = parsed && raw_text && strcmp(raw_text, file_text) != 0;
        if (!at_default)
            not_default++;

        note[0] = '\0';
        if (overridden)
            snprintf(note, sizeof note, " (overridden: %s)",
                     eff_text[0] ? cfg_clip(shown, sizeof shown, eff_text, 100)
                                 : "\"\"");
        else if (reads_otherwise)
            snprintf(note, sizeof note, " (reads as: %s)",
                     file_text[0] ? cfg_clip(shown, sizeof shown, file_text, 100)
                                  : "\"\"");

        if (at_default && !overridden && !reads_otherwise)
            HLOGD("config", "%s = %s%s", key, val, note);
        else
            HLOGI("config", "%s = %s%s", key, val, note);
    }
    iniparser_freedict(ini);

    /* A file that no longer reads as it did gives no file-alone config to
     * compare with: what startup set is not told apart from it then. */
    int set = parsed ? cfg_log_set_at_startup(present, &file_cfg, eff) : 0;
    char also[48] = "";
    if (set)
        snprintf(also, sizeof also, ", %d set at startup", set);

    char path[304];
    cfg_clip(path, sizeof path, ini_path, 300);
    if (unknown)
        HLOGI("config", "%s: %d setting%s, %d not at default, %d unknown key%s "
                       "not read%s", path, n, n == 1 ? "" : "s", not_default,
              unknown, unknown == 1 ? "" : "s", also);
    else
        HLOGI("config", "%s: %d setting%s, %d not at default%s", path, n,
              n == 1 ? "" : "s", not_default, also);
}
