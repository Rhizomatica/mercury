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

// WebSocket-based UI communication between Mercury backend and MercuryQT UI.
// Publisher threads broadcast status/device lists; command callback handles
// incoming UI commands via the websocket server.

#include <stdio.h>
#include <stdlib.h>
#include <limits.h>
#include <string.h>
#include <stdarg.h>
#include <time.h>
#include <errno.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <math.h>

#include "../common/os_interop.h"


#include "ui_communication.h"
#include "ui_transport.h"
#include "ui_status.h"

#include "../datalink_arq/arq.h"
#include "../datalink_arq/arq_protocol.h"   /* arq_answer_bw500 */
#include "../data_interfaces/net.h"
#include "../data_interfaces/tcp_interfaces.h"
#include "../common/hermes_log.h"
#include "../common/message_store.h"
#include "../modem/freedv/modem_stats.h"
#include "ui_history.h"
#include "../modem/freedv/freedv_api.h"
#include "../modem/modem_mfsk.h"   /* MERCURY_MODE_MFSK */
#include "../modem/modem_psk.h"    /* MERCURY_MODE_PSK3 */
#include "../modem/modem.h"
#include "../datalink_broadcast/bcast_status.h"
#include "../common/mercury_cli.h"
#include "../radio_io/radio_io.h"  /* RADIO_TYPE_NONE */
#include "../radio_io/rigctl_parse.h"  /* preload_radio_list */

#include "../audioio/audioio.h"

/* The enumerator writes rows this wide and we copy them straight into
 * ui_device_t; if the UI struct were ever the narrower of the two, long
 * PulseAudio node names would be cut again exactly as in issue #185. */
_Static_assert(AUDIO_DEV_STR_MAX >= UI_DEV_ID_MAX,
               "device id rows must not be narrower than ui_device_t.id");

// Mercury's run flag, defined in common/mercury_engine.c
/* Must match the definition in common/mercury_engine.c: _Atomic, not
 * volatile.  This global is written from the termination signal handler and
 * polled by every worker loop; volatile orders nothing between threads, and
 * declaring the same object differently in different translation units is
 * undefined behaviour on top of that.  Plain assignment and test still work. */
extern _Atomic bool mercury_stop;

#define UI_LOG_TAG "ui-comm"

/* Escape strings inserted into JSON values. */
static bool ui_json_escape_string(const char *src, char *dst, size_t cap)
{
    static const char hex[] = "0123456789abcdef";
    size_t out = 0;

    if (!src || !dst || cap == 0) return false;

    for (const unsigned char *p = (const unsigned char *)src; *p; ++p) {
        unsigned char c = *p;
        char e[6];
        size_t n = 1;

        switch (c) {
        case '"':  e[0] = '\\'; e[1] = '"';  n = 2; break;
        case '\\': e[0] = '\\'; e[1] = '\\'; n = 2; break;
        case '\b': e[0] = '\\'; e[1] = 'b'; n = 2; break;
        case '\f': e[0] = '\\'; e[1] = 'f'; n = 2; break;
        case '\n': e[0] = '\\'; e[1] = 'n'; n = 2; break;
        case '\r': e[0] = '\\'; e[1] = 'r'; n = 2; break;
        case '\t': e[0] = '\\'; e[1] = 't'; n = 2; break;
        default:
            if (c < 0x20) {
                e[0] = '\\'; e[1] = 'u'; e[2] = '0'; e[3] = '0';
                e[4] = hex[c >> 4]; e[5] = hex[c & 15]; n = 6;
            } else e[0] = (char)c;
        }

        if (out + n >= cap) { dst[0] = '\0'; return false; }
        memcpy(dst + out, e, n);
        out += n;
    }

    dst[out] = '\0';
    return true;
}

static const char *ui_arq_mode_name(int mode)
{
    switch (mode)
    {
    case FREEDV_MODE_DATAC1: return "DATAC1";
    case FREEDV_MODE_DATAC3: return "DATAC3";
    case FREEDV_MODE_DATAC4: return "DATAC4";
    case FREEDV_MODE_DATAC15: return "DATAC15";
    case FREEDV_MODE_DATAC17: return "DATAC17";
    case FREEDV_MODE_QAM16C2: return "QAM16C2";
    case FREEDV_MODE_DATAC17W: return "DATAC17W";
    case FREEDV_MODE_QAM16C2W: return "QAM16C2W";
    case FREEDV_MODE_DATAN1: return "DATAN1";
    case FREEDV_MODE_QAM16N1: return "QAM16N1";
    case FREEDV_MODE_QAM16N2: return "QAM16N2";
    case FREEDV_MODE_QAM64C2: return "QAM64C2";
    case FREEDV_MODE_QAM64C2W: return "QAM64C2W";
    case MERCURY_MODE_MFSK: return "MFSK";
    case MERCURY_MODE_MFSK_N32: return "MFSK500";
    case MERCURY_MODE_MFSK_W2:  return "MFSK2K";
    case MERCURY_MODE_MFSK_W4:  return "MFSK2K-16";
    case MERCURY_MODE_MFSK_SC:     return "MFSK-SC";
    case MERCURY_MODE_MFSK_N32_SC: return "MFSK500-SC";
    case MERCURY_MODE_PSK3:     return "PSK3";
    case MERCURY_MODE_PSKC:     return "PSKC";
    default: return "";
    }
}

// Called by the WebSocket server thread when a new UI client connects.
// Sets pending flags so the publisher sends device lists and radio list.
static void ws_connect_handler(void *user_data)
{
    ui_ctx_t *ctx = (ui_ctx_t *)user_data;
    if (ctx) {
        ctx->soundcard_list_pending = 1;
        ctx->radio_list_pending = 1;
        ctx->history_pending = 1;
    }
}

/* Latest gathered status, published by ui_publisher_thread and read by the
 * embedded UI across the CGo bridge.  The publisher owns the gathering; the
 * bridge only ever copies out, so a slow or stopped UI can never hold up the
 * engine. */
static pthread_mutex_t g_status_lock = PTHREAD_MUTEX_INITIALIZER;
static ui_status_t     g_status;
static bool            g_status_valid = false;

/* The running UI context, so the CGo bridge can route commands through the
 * same handler the websocket uses.  Set by ui_comm_init(), cleared by
 * ui_comm_shutdown(). */
static ui_ctx_t       *g_ui_ctx = NULL;

static int ui_apply_ptt_config(ui_ctx_t *ctx, const ptt_config_t *config)
{
    int rc = radio_io_restart(config);

    /* Persist valid settings even if the radio is currently off or unplugged so
     * the operator does not lose their radio model / port selection on restart.
     * Invalid inputs were already rejected before calling this helper. */
    pthread_mutex_lock(&ctx->cfg_mutex);
    ctx->cfg.ptt = *config;
    if (ctx->cfg_path[0] && cfg_write(&ctx->cfg, ctx->cfg_path))
        HLOGI(UI_LOG_TAG, "Config saved to %s", ctx->cfg_path);
    pthread_mutex_unlock(&ctx->cfg_mutex);

    ctx->radio_list_pending = 1;
    if (rc != 0)
    {
        HLOGE(UI_LOG_TAG, "PTT restart failed (method=%s device=%s rc=%d); settings saved for next start",
              cfg_ptt_method_name(config->method), config->device, rc);
        return rc;
    }

    HLOGI(UI_LOG_TAG, "PTT restarted (method=%s device=%s)",
          cfg_ptt_method_name(config->method),
          config->device[0] ? config->device : "none");
    return 0;
}

// ---------------- WS COMMAND CALLBACK ----------------
// Called by the websocket server thread when a command JSON arrives from UI.
static int ws_command_handler(const ws_command_t *cmd, void *user_data)
{
    return ui_comm_handle_command((ui_ctx_t *)user_data, cmd);
}

/* Every UI command lands here, whether it arrived as websocket JSON from a
 * remote client or as a direct call from the embedded UI.  One implementation
 * means local and remote cannot diverge in behaviour. */
int ui_comm_handle_command(ui_ctx_t *ctx, const ws_command_t *cmd)
{
    if (!ctx || !cmd)
        return -1;

    HLOGI(UI_LOG_TAG, "WS CMD from UI: command=\"%s\" value=\"%s\" value2=\"%s\" value3=\"%s\" value4=\"%s\" value5=\"%s\" value6=\"%s\" value7=\"%s\"",
          cmd->command, cmd->value, cmd->value2, cmd->value3, cmd->value4,
          cmd->value5, cmd->value6, cmd->value7);

    if (strcmp(cmd->command, "set_audio_config") == 0) {
        // value = capture_dev, value2 = playback_dev, value3 = input_channel,
        // value4 = audio subsystem name ("alsa", "pulse", ...; optional).
        int new_audio_system = -1;
        if (cmd->value4[0])
        {
            new_audio_system = cfg_sound_system_parse(cmd->value4);
            if (new_audio_system < 0)
            {
                HLOGE(UI_LOG_TAG, "Invalid audio subsystem from UI: %s", cmd->value4);
                return -1;
            }
        }
        int current_system = atomic_load_explicit(&ctx->audio_system, memory_order_relaxed);
        bool subsystem_changed = (new_audio_system >= 0 &&
                                  new_audio_system != current_system);
        bool have_capture = cmd->value[0] != '\0';
        bool have_playback = cmd->value2[0] != '\0';

        /* Refuse to open or persist an unresolved ALSA mismatch placeholder on
         * the current subsystem.  If the operator switches subsystem while a
         * client sends the old __unresolved__: placeholder, drop it so the new
         * subsystem resolves its own default cleanly. */
        static const char k_unresolved_prefix[] = "__unresolved__:";
        size_t prefix_len = sizeof(k_unresolved_prefix) - 1;
        bool cap_has_prefix = have_capture && strncmp(cmd->value, k_unresolved_prefix, prefix_len) == 0;
        bool play_has_prefix = have_playback && strncmp(cmd->value2, k_unresolved_prefix, prefix_len) == 0;
        if (!subsystem_changed &&
            (cap_has_prefix || play_has_prefix ||
             (!have_capture && audioio_device_unresolved(1)) ||
             (!have_playback && audioio_device_unresolved(0))))
        {
            HLOGW(UI_LOG_TAG, "Refusing to apply unresolved audio device -- select a connected device");
            return -1;
        }
        if (cap_has_prefix)
            have_capture = false;
        if (play_has_prefix)
            have_playback = false;

        if (have_capture)
        {
            strncpy(ctx->selected_capture_dev, cmd->value,
                    sizeof(ctx->selected_capture_dev) - 1);
            ctx->selected_capture_dev[sizeof(ctx->selected_capture_dev) - 1] = '\0';
        }
        HLOGI(UI_LOG_TAG, "Capture device set to: %s", ctx->selected_capture_dev);

        if (have_playback)
        {
            strncpy(ctx->selected_playback_dev, cmd->value2,
                    sizeof(ctx->selected_playback_dev) - 1);
            ctx->selected_playback_dev[sizeof(ctx->selected_playback_dev) - 1] = '\0';
        }
        HLOGI(UI_LOG_TAG, "Playback device set to: %s", ctx->selected_playback_dev);

        if (strcmp(cmd->value3, "right") == 0)
            ctx->rx_input_channel = 1;  // RIGHT
        else if (strcmp(cmd->value3, "stereo") == 0)
            ctx->rx_input_channel = 2;  // STEREO
        else
            ctx->rx_input_channel = 0;  // LEFT (default)
        HLOGI(UI_LOG_TAG, "Input channel set to: %s (%d)",
              cmd->value3, ctx->rx_input_channel);

        int active_system = current_system;
        if (subsystem_changed)
        {
            active_system = new_audio_system;
            atomic_store_explicit(&ctx->audio_system, active_system, memory_order_relaxed);
            /* Device ids are subsystem-specific.  When the operator switches
             * subsystem without choosing a device in the same breath, drop the
             * stale ids so the new subsystem resolves its own default device. */
            if (!have_capture)
                ctx->selected_capture_dev[0] = '\0';
            if (!have_playback)
                ctx->selected_playback_dev[0] = '\0';
            HLOGI(UI_LOG_TAG, "Audio subsystem switched to %s",
                  cfg_sound_system_name(active_system));
        }

        HLOGI(UI_LOG_TAG, "Restarting audioio subsystem (subsystem=%s capture=%s playback=%s channel=%d)",
              cfg_sound_system_name(active_system),
              ctx->selected_capture_dev, ctx->selected_playback_dev, ctx->rx_input_channel);
        audioio_restart(ctx->selected_capture_dev, ctx->selected_playback_dev,
                        active_system, ctx->rx_input_channel);

        /* Don't write a configuration that demonstrably failed into
         * mercury.ini: the operator would restart straight back into the
         * broken state.  audioio_restart reset the health flags before
         * spawning the new threads, so wait for them to reach RUNNING or
         * FAILED. */
        int health = audioio_wait_healthy(3000);
        if (health == 0)
        {
            HLOGI(UI_LOG_TAG, "Audioio subsystem restarted successfully");

            // Persist audio config to INI
            pthread_mutex_lock(&ctx->cfg_mutex);
            strncpy(ctx->cfg.input_device, ctx->selected_capture_dev,
                    sizeof(ctx->cfg.input_device) - 1);
            ctx->cfg.input_device[sizeof(ctx->cfg.input_device) - 1] = '\0';
            strncpy(ctx->cfg.output_device, ctx->selected_playback_dev,
                    sizeof(ctx->cfg.output_device) - 1);
            ctx->cfg.output_device[sizeof(ctx->cfg.output_device) - 1] = '\0';
            /* With their names, which find them if Windows gives them new
             * ids (audioio_set_saved_device_names). */
            audioio_device_name(active_system, 1 /* capture */, ctx->cfg.input_device,
                                ctx->cfg.input_device_name, sizeof(ctx->cfg.input_device_name));
            audioio_device_name(active_system, 0 /* playback */, ctx->cfg.output_device,
                                ctx->cfg.output_device_name, sizeof(ctx->cfg.output_device_name));
            ctx->cfg.capture_channel = ctx->rx_input_channel;
            ctx->cfg.sound_system = active_system;
            if (ctx->cfg_path[0] && cfg_write(&ctx->cfg, ctx->cfg_path))
                HLOGI(UI_LOG_TAG, "Config saved to %s", ctx->cfg_path);
            pthread_mutex_unlock(&ctx->cfg_mutex);
        }
        else
        {
            char why[192] = "";
            audioio_health_reason(why, sizeof(why));
            if (health == -1)
                HLOGE(UI_LOG_TAG, "Audio subsystem %s failed to start: %s",
                      cfg_sound_system_name(active_system),
                      why[0] ? why : "unknown error");
            else
                HLOGW(UI_LOG_TAG, "Audio subsystem %s did not report health in time; "
                                  "not persisting config", cfg_sound_system_name(active_system));
        }

        /* The device list depends on the subsystem; republish it for any
         * remote UI so it reflects the new selection (and new device set). */
        ctx->soundcard_list_pending = 1;

    } else if (strcmp(cmd->command, "set_ptt_config") == 0) {
        ptt_config_t config;
        radio_io_get_config(&config);

        if (!cfg_ptt_config_set_method(&config, cmd->value)) {
            HLOGE(UI_LOG_TAG, "Invalid PTT method from UI: %s", cmd->value);
            return -1;
        }

        /* GPIO carries its chip in value2; the serial/Hamlib device stays. */
        if (config.method != PTT_METHOD_GPIO)
            snprintf(config.device, sizeof(config.device), "%s", cmd->value2);
        if (cmd->value3[0])
            config.hamlib_model = atoi(cmd->value3);
        if (cmd->value4[0])
            config.hamlib_serial_speed = atoi(cmd->value4);
        if (config.hamlib_serial_speed < 0)
            config.hamlib_serial_speed = 0;

        /* GPIO PTT reuses the existing WS command fields:
         *   value2 = gpio chip
         *   value6 = invert (true/false)
         *   value7 = BCM GPIO line
         *
         * Do not run the serial/CM108 parsers for GPIO: their value7
         * range is deliberately limited to CM108 GPIO 1..4. */
        if (config.method == PTT_METHOD_GPIO) {
            if (cmd->value2[0])
                snprintf(config.gpio_chip, sizeof(config.gpio_chip), "%s",
                         cmd->value2);

            if (cmd->value6[0]) {
                if (strcmp(cmd->value6, "true") == 0 ||
                    strcmp(cmd->value6, "1") == 0) {
                    config.gpio_invert = true;
                } else if (strcmp(cmd->value6, "false") == 0 ||
                           strcmp(cmd->value6, "0") == 0) {
                    config.gpio_invert = false;
                } else {
                    HLOGE(UI_LOG_TAG, "Invalid GPIO inversion from UI: %s",
                          cmd->value6);
                    return -1;
                }
            }

            if (cmd->value7[0]) {
                char *end = NULL;
                errno = 0;
                unsigned long gpio = strtoul(cmd->value7, &end, 10);
                if (cmd->value7[0] == '-' || errno == ERANGE ||
                    !end || end == cmd->value7 || *end != '\0' ||
                    gpio > INT_MAX) {
                    HLOGE(UI_LOG_TAG, "Invalid GPIO line from UI: %s",
                          cmd->value7);
                    return -1;
                }
                config.gpio_line = (unsigned int)gpio;
            }
        } else {
            /* Older clients omit the advanced fields; retain their current
             * values in that case so applying an unrelated PTT change is safe. */
            if (cmd->value5[0] &&
                !cfg_ptt_line_parse(cmd->value5, &config.serial_line)) {
                HLOGE(UI_LOG_TAG, "Invalid serial PTT line from UI: %s", cmd->value5);
                return -1;
            }
            if (cmd->value6[0] &&
                !cfg_ptt_invert_parse(cmd->value6, &config.serial_invert_rts,
                                      &config.serial_invert_dtr)) {
                HLOGE(UI_LOG_TAG, "Invalid serial PTT inversion from UI: %s", cmd->value6);
                return -1;
            }
            if (cmd->value7[0]) {
                char *end = NULL;
                long gpio = strtol(cmd->value7, &end, 10);
                if (!end || *end != '\0' || gpio < 1 || gpio > 4) {
                    HLOGE(UI_LOG_TAG, "Invalid CM108 GPIO from UI: %s", cmd->value7);
                    return -1;
                }
                config.cm108_gpio = (int)gpio;
            }
        }

        if (config.method == PTT_METHOD_HAMLIB && config.hamlib_model <= 0) {
            HLOGE(UI_LOG_TAG, "Hamlib PTT requires a positive model ID");
            return -1;
        }
        if (config.method == PTT_METHOD_SERIAL && !config.device[0]) {
            HLOGE(UI_LOG_TAG, "Serial RTS PTT requires a device path");
            return -1;
        }
        return ui_apply_ptt_config(ctx, &config);

    } else if (strcmp(cmd->command, "set_waterfall") == 0) {
        bool enable = (strcmp(cmd->value, "off") != 0);
        ui_comm_set_waterfall(enable);
        HLOGI(UI_LOG_TAG, "Waterfall %s by UI command", enable ? "enabled" : "disabled");

    } else if (strcmp(cmd->command, "set_tcp_ports") == 0) {
        /* The TNC ports (issue #722): value = ARQ base port (control; data is
         * base + 1), value2 = broadcast port.  Saved to mercury.ini and used
         * from the next start: the listeners are not moved under a client
         * that may be connected to them. */
        char *end1 = NULL, *end2 = NULL;
        long arq = strtol(cmd->value, &end1, 10);
        long bc  = strtol(cmd->value2, &end2, 10);
        if (!cmd->value[0] || *end1 || !cmd->value2[0] || *end2) {
            HLOGE(UI_LOG_TAG, "set_tcp_ports: ports must be numbers (got \"%s\", \"%s\")",
                  cmd->value, cmd->value2);
            return -1;
        }
        const char *why = ui_comm_tcp_ports_problem(arq, bc, ctx->ws_port);
        if (why) {
            HLOGE(UI_LOG_TAG, "set_tcp_ports: %s", why);
            return -1;
        }
        /* Unlike the live settings, this one does nothing until it is on
         * disk: an unsaved change must be an error the UI can show, not a
         * "saved" that the next start contradicts. */
        pthread_mutex_lock(&ctx->cfg_mutex);
        int old_arq = ctx->cfg.arq_tcp_base_port;
        int old_bc  = ctx->cfg.broadcast_tcp_port;
        ctx->cfg.arq_tcp_base_port  = (int)arq;
        ctx->cfg.broadcast_tcp_port = (int)bc;
        bool saved = ctx->cfg_path[0] && cfg_write(&ctx->cfg, ctx->cfg_path);
        if (!saved) {
            /* Put them back, so a later save of another setting does not
             * write ports the operator was told were not saved. */
            ctx->cfg.arq_tcp_base_port  = old_arq;
            ctx->cfg.broadcast_tcp_port = old_bc;
        }
        pthread_mutex_unlock(&ctx->cfg_mutex);
        if (!saved) {
            HLOGE(UI_LOG_TAG, "set_tcp_ports: cannot save to \"%s\"; ports unchanged",
                  ctx->cfg_path);
            return -1;
        }
        HLOGI(UI_LOG_TAG, "TCP ports saved to %s: ARQ %ld/%ld, broadcast %ld, used from the next start",
              ctx->cfg_path, arq, arq + 1, bc);

    } else if (strcmp(cmd->command, "set_answer_bw500") == 0) {
        /* Settings > Connections, "Accept 500 Hz connections" (VARA HF has
         * the same box): arq:answer_bw500, value "on" or "off".  Live from
         * the next CALL, and saved to mercury.ini. */
        bool on;
        if (strcmp(cmd->value, "on") == 0)
            on = true;
        else if (strcmp(cmd->value, "off") == 0)
            on = false;
        else {
            HLOGE(UI_LOG_TAG, "set_answer_bw500: value must be on or off (got \"%s\")", cmd->value);
            return -1;
        }
        arq_protocol_set_answer_bw500(on);
        HLOGI(UI_LOG_TAG, "500 Hz connections %s by UI command (arq:answer_bw500 = %s)",
              on ? "accepted" : "refused", on ? "true" : "false");
        pthread_mutex_lock(&ctx->cfg_mutex);
        ctx->cfg.answer_bw500 = on;
        bool saved = ctx->cfg_path[0] && cfg_write(&ctx->cfg, ctx->cfg_path);
        pthread_mutex_unlock(&ctx->cfg_mutex);
        if (!saved) {
            HLOGE(UI_LOG_TAG, "set_answer_bw500: in use now, but not saved to \"%s\"", ctx->cfg_path);
            return -1;
        }
        HLOGI(UI_LOG_TAG, "Config saved to %s", ctx->cfg_path);

    } else if (strcmp(cmd->command, "set_tx_gain") == 0) {
        /* value carries the dB string; clamp to plan range and convert to
         * linear before pushing to the modulator.  Persist to INI so the
         * next start picks it up automatically. */
        float db = (float)atof(cmd->value);
        if (!isfinite(db)) db = 0.0f;  /* reject NaN/Inf from a bad client */
        if (db < -20.0f) db = -20.0f;
        if (db >  20.0f) db =  20.0f;
        float linear = powf(10.0f, db / 20.0f);
        modem_set_tx_gain(linear);
        HLOGI(UI_LOG_TAG, "TX gain set to %.2f dB (linear=%.4f)", db, linear);
        pthread_mutex_lock(&ctx->cfg_mutex);
        ctx->cfg.tx_gain_db = db;
        if (ctx->cfg_path[0] && cfg_write(&ctx->cfg, ctx->cfg_path))
            HLOGI(UI_LOG_TAG, "Config saved to %s", ctx->cfg_path);
        pthread_mutex_unlock(&ctx->cfg_mutex);

    } else if (strcmp(cmd->command, "set_hl2_config") == 0) {
        /* The Hermes-Lite 2's radio settings: value = frequency (Hz), value2
         * = RX gain (dB), value3 = TX drive (0..255), value4 = PA ("1"/"0").
         * An empty value keeps the current one.  Live, and persisted. */
        audioio_hl2_settings hl2;
        audioio_hl2_get(&hl2);
        if (cmd->value[0]) {
            long long hz = atoll(cmd->value);
            if (hz < 0 || hz > 38400000) {
                HLOGW(UI_LOG_TAG, "set_hl2_config: frequency %s Hz out of range", cmd->value);
                return -1;
            }
            hl2.frequency_hz = (uint64_t)hz;
        }
        if (cmd->value2[0]) hl2.rx_gain_db = atoi(cmd->value2);
        if (cmd->value3[0]) hl2.tx_drive = atoi(cmd->value3);
        if (cmd->value4[0]) hl2.pa = strcmp(cmd->value4, "0") != 0;
        audioio_hl2_set(&hl2);
        audioio_hl2_get(&hl2);                       /* as clamped */
        HLOGI(UI_LOG_TAG, "HL2: %.3f kHz, RX gain %d dB, drive %d, PA %s",
              hl2.frequency_hz / 1000.0, hl2.rx_gain_db, hl2.tx_drive, hl2.pa ? "on" : "off");
        pthread_mutex_lock(&ctx->cfg_mutex);
        ctx->cfg.hl2_frequency_hz = (uint32_t)hl2.frequency_hz;
        ctx->cfg.hl2_rx_gain_db = hl2.rx_gain_db;
        ctx->cfg.hl2_tx_drive = hl2.tx_drive;
        ctx->cfg.hl2_pa = hl2.pa;
        if (ctx->cfg_path[0] && cfg_write(&ctx->cfg, ctx->cfg_path))
            HLOGI(UI_LOG_TAG, "Config saved to %s", ctx->cfg_path);
        pthread_mutex_unlock(&ctx->cfg_mutex);

    } else if (strcmp(cmd->command, "set_callsign") == 0) {
        /* The embedded client persists its "My callsign" here so the operator's
         * callsign survives a restart instead of falling back to "NOCALL"
         * (issue #381). */
        pthread_mutex_lock(&ctx->cfg_mutex);
        strncpy(ctx->cfg.callsign, cmd->value, sizeof(ctx->cfg.callsign) - 1);
        ctx->cfg.callsign[sizeof(ctx->cfg.callsign) - 1] = '\0';
        if (ctx->cfg_path[0] && cfg_write(&ctx->cfg, ctx->cfg_path))
            HLOGI(UI_LOG_TAG, "Config saved to %s", ctx->cfg_path);
        pthread_mutex_unlock(&ctx->cfg_mutex);

    } else if (strcmp(cmd->command, "refresh_devices") == 0) {
        /* Re-list the audio devices for every client.  The list is read when
         * a client connects and after set_audio_config; a device plugged in
         * later (a Digirig on a Mac, issue #556) showed up only after a
         * restart.  The UI sends this when the Soundcards dialog opens. */
        ctx->soundcard_list_pending = 1;

    } else {
        HLOGW(UI_LOG_TAG, "Unknown UI command: %s", cmd->command);
        return -1;
    }

    return 0;
}

void ui_comm_set_waterfall(bool enabled)
{
    ui_ctx_t *ctx = g_ui_ctx;
    if (!ctx)
        return;
    modem_set_spectrum_enabled(enabled);

    pthread_mutex_lock(&ctx->cfg_mutex);
    ctx->waterfall_enabled = enabled;
    ctx->cfg.waterfall_enabled = enabled;

    if (enabled) {
        if (ctx->spec_tid == 0) {
            atomic_store_explicit(&ctx->spec_run, true, memory_order_relaxed);
            if (pthread_create(&ctx->spec_tid, NULL, spectrum_publisher_thread, ctx) != 0) {
                atomic_store_explicit(&ctx->spec_run, false, memory_order_relaxed);
                ctx->spec_tid = 0;
                HLOGE(UI_LOG_TAG, "pthread_create(spec) failed: %s", strerror(errno));
            } else {
                HLOGI(UI_LOG_TAG, "Spectrum publisher thread started (delayed start)");
            }
        }
    } else {
        if (ctx->spec_tid != 0) {
            atomic_store_explicit(&ctx->spec_run, false, memory_order_relaxed);
            pthread_join(ctx->spec_tid, NULL);
            ctx->spec_tid = 0;
            HLOGI(UI_LOG_TAG, "Spectrum publisher thread stopped");
        }
    }

    if (ctx->cfg_path[0] && cfg_write(&ctx->cfg, ctx->cfg_path))
        HLOGI(UI_LOG_TAG, "Config saved to %s", ctx->cfg_path);
    pthread_mutex_unlock(&ctx->cfg_mutex);
}

void ui_comm_get_tcp_ports(int *arq_base_port, int *broadcast_port)
{
    ui_ctx_t *ctx = g_ui_ctx;
    if (!ctx) {
        if (arq_base_port) *arq_base_port = DEFAULT_ARQ_PORT;
        if (broadcast_port) *broadcast_port = DEFAULT_BROADCAST_PORT;
        return;
    }
    if (arq_base_port) *arq_base_port = ctx->live_arq_tcp_base_port;
    if (broadcast_port) *broadcast_port = ctx->live_broadcast_tcp_port;
}

void ui_comm_get_saved_tcp_ports(int *arq_base_port, int *broadcast_port)
{
    ui_ctx_t *ctx = g_ui_ctx;
    if (!ctx) {
        if (arq_base_port) *arq_base_port = DEFAULT_ARQ_PORT;
        if (broadcast_port) *broadcast_port = DEFAULT_BROADCAST_PORT;
        return;
    }
    pthread_mutex_lock(&ctx->cfg_mutex);
    if (arq_base_port) *arq_base_port = ctx->cfg.arq_tcp_base_port;
    if (broadcast_port) *broadcast_port = ctx->cfg.broadcast_tcp_port;
    pthread_mutex_unlock(&ctx->cfg_mutex);
}

const char *ui_comm_tcp_ports_problem(long arq_base_port, long broadcast_port,
                                      int ui_port)
{
    /* The ranges are cfg_port_ok's, as the file and the -p/-b flags check. */
    if (!cfg_port_ok(arq_base_port, CFG_PORT_ARQ_BASE))
        return "the ARQ base port must be 1-65534 (its data port is base + 1)";
    if (!cfg_port_ok(broadcast_port, CFG_PORT_BROADCAST))
        return "the broadcast port must be 1-65535";
    if (broadcast_port == arq_base_port || broadcast_port == arq_base_port + 1)
        return "the broadcast port must not be the ARQ control or data port";
    if (ui_port > 0 && (ui_port == arq_base_port || ui_port == arq_base_port + 1 ||
                        ui_port == broadcast_port))
        return "the port is already the UI port";
    return NULL;
}

// ---------------- UI PUBLISHER THREAD ----------------
// Periodically gathers modem/ARQ/network status and sends it to the UI.

/* ---- Device enumeration ----------------------------------------------------
 * One implementation per list, used by the websocket publisher and by the
 * embedded UI through the bridge.  The websocket path used to build its JSON
 * inline from get_soundcard_list(); routing both through here is what keeps a
 * local UI and a remote one showing the same devices and the same selection. */

int ui_comm_get_audio_devices(ui_device_kind_t kind, ui_device_t *out, int max,
                              char *selected, size_t sel_len)
{
    ui_ctx_t *ctx = g_ui_ctx;
    if (!ctx || !out || max <= 0)
        return 0;

    /* get_soundcard_list() takes mode 1 = capture, 0 = playback. */
    int mode = (kind == UI_DEV_CAPTURE) ? 1 : 0;

    /* Heap: 32 rows x AUDIO_DEV_STR_MAX x 2 arrays is 16 KB, and this is
     * called from the websocket publisher thread, whose stack is 512 KB by
     * default on macOS. */
    char (*ids)[AUDIO_DEV_STR_MAX]   = malloc(sizeof(*ids)   * 32);
    char (*names)[AUDIO_DEV_STR_MAX] = malloc(sizeof(*names) * 32);
    if (!ids || !names) {
        free(ids); free(names);
        HLOGE(UI_LOG_TAG, "out of memory enumerating audio devices");
        return 0;
    }

    int cap = (max < 32) ? max : 32;
    int subsys = atomic_load_explicit(&ctx->audio_system, memory_order_relaxed);
    int count = get_soundcard_list(subsys, mode, ids, names, cap);
    if (count < 0)
        count = 0;

    for (int i = 0; i < count; i++)
    {
        /* Bound the read as well as the write: if a backend ever handed back
         * an unterminated row, "%s" would run on into the next one. */
        snprintf(out[i].id,   sizeof(out[i].id),   "%.*s", (int)sizeof(ids[i]) - 1, ids[i]);
        snprintf(out[i].name, sizeof(out[i].name), "%.*s", (int)sizeof(names[i]) - 1, names[i]);
    }

    ui_devices_disambiguate(out, count);

    const char *sel = (kind == UI_DEV_CAPTURE) ? ctx->selected_capture_dev
                                               : ctx->selected_playback_dev;
    bool unresolved = audioio_device_unresolved(mode);
    if (selected && sel_len)
    {
        if (unresolved && sel[0] != '\0')
            snprintf(selected, sel_len, "__unresolved__:%.*s",
                     (int)sel_len - 16, sel);
        else
            snprintf(selected, sel_len, "%s", sel);
    }

    /* Keep a saved device visible when it is absent from enumeration (e.g.
     * radio powered off or USB codec unplugged) or when an ALSA index was
     * reused by a different card (unresolved mismatch), so the UI does not
     * fall back to "default" or highlight the wrong card.  Prefer the saved
     * friendly name over raw IDs/GUIDs.  Skip subsystems that never enumerate
     * devices (RTP/FIFO/SOCK/NULL/SHM), where a configured address/path is
     * valid despite an empty list. */
    bool enumerates = (subsys != AUDIO_SUBSYSTEM_SHM &&
                       subsys != AUDIO_SUBSYSTEM_NULL &&
                       subsys != AUDIO_SUBSYSTEM_FIFO &&
                       subsys != AUDIO_SUBSYSTEM_SOCK &&
                       subsys != AUDIO_SUBSYSTEM_RTP);
    if (enumerates && sel[0] != '\0' && strcmp(sel, "default") != 0 && count < max)
    {
        bool found = false;
        if (!unresolved)
        {
            for (int i = 0; i < count; i++)
            {
                if (strcmp(out[i].id, sel) == 0)
                {
                    found = true;
                    break;
                }
            }
        }
        if (!found)
        {
            char label[sizeof(out[0].name)] = "";
            pthread_mutex_lock(&ctx->cfg_mutex);
            const char *cfg_id = (kind == UI_DEV_CAPTURE) ? ctx->cfg.input_device
                                                          : ctx->cfg.output_device;
            const char *cfg_name = (kind == UI_DEV_CAPTURE) ? ctx->cfg.input_device_name
                                                            : ctx->cfg.output_device_name;
            if (cfg_name[0] && strcmp(cfg_id, sel) == 0)
                snprintf(label, sizeof(label), "%.*s", (int)sizeof(label) - 1, cfg_name);
            pthread_mutex_unlock(&ctx->cfg_mutex);

            if (!label[0])
                snprintf(label, sizeof(label), "%.*s", (int)sizeof(label) - 1, sel);

            if (unresolved)
                snprintf(out[count].id, sizeof(out[count].id), "__unresolved__:%.*s",
                         (int)sizeof(out[count].id) - 16, sel);
            else
                snprintf(out[count].id, sizeof(out[count].id), "%.*s",
                         (int)sizeof(out[count].id) - 1, sel);
            /* Leave room for " (not connected)" (16 chars + NUL). */
            snprintf(out[count].name, sizeof(out[count].name), "%.*s (not connected)",
                     (int)sizeof(out[count].name) - 17, label);
            count++;
        }
    }

    free(ids);
    free(names);
    return count;
}

int ui_comm_get_radio_list(ui_device_t *out, int max, char *selected, size_t sel_len,
                           char *device_path, size_t dev_len, int *serial_speed,
                           char *ptt_method, size_t method_len,
                           char *ptt_line, size_t line_len,
                           char *ptt_invert, size_t invert_len,
                           int *cm108_gpio)
{
    ui_ctx_t *ctx = g_ui_ctx;
    if (!ctx || !out || max <= 0)
        return 0;

    ptt_config_t config;
    radio_io_get_config(&config);

    if (selected && sel_len)
    {
        if (config.hamlib_model > 0)
            snprintf(selected, sel_len, "%d", config.hamlib_model);
        else
            selected[0] = '\0';
    }
    if (device_path && dev_len)
    {
        snprintf(device_path, dev_len, "%s", config.device);
    }
    if (serial_speed)
        *serial_speed = config.hamlib_serial_speed;
    if (ptt_method && method_len)
        snprintf(ptt_method, method_len, "%s",
                 cfg_ptt_method_name(config.method));
    if (ptt_line && line_len)
        snprintf(ptt_line, line_len, "%s",
                 cfg_ptt_line_name(config.serial_line));
    if (ptt_invert && invert_len)
        snprintf(ptt_invert, invert_len, "%s",
                 cfg_ptt_invert_name(config.serial_invert_rts,
                                     config.serial_invert_dtr));
    if (cm108_gpio)
        *cm108_gpio = config.cm108_gpio;

    /* "None" is always first: switching the radio off is a choice, not the
     * absence of one. */
    int n = 0;
    snprintf(out[n].name, sizeof(out[n].name), "None");
    snprintf(out[n].id,   sizeof(out[n].id),   "%d", RADIO_TYPE_NONE);
    n++;

    char (*radio_ids)[16]   = malloc(sizeof(*radio_ids)   * 512);
    char (*radio_names)[64] = malloc(sizeof(*radio_names) * 512);
    if (!radio_ids || !radio_names)
    {
        HLOGE(UI_LOG_TAG, "Failed to allocate radio list arrays");
        free(radio_ids);
        free(radio_names);
        return n;
    }

    int count = radio_io_get_radio_list(radio_ids, radio_names, 512);
    for (int i = 0; i < count && n < max; i++, n++)
    {
        snprintf(out[n].id,   sizeof(out[n].id),   "%s", radio_ids[i]);
        snprintf(out[n].name, sizeof(out[n].name), "%s", radio_names[i]);
    }

    free(radio_ids);
    free(radio_names);
    return n;
}

int ui_comm_get_input_channel(void)
{
    ui_ctx_t *ctx = g_ui_ctx;
    return ctx ? ctx->rx_input_channel : 0;
}

const char *ui_comm_get_audio_system(void)
{
    ui_ctx_t *ctx = g_ui_ctx;
    if (!ctx)
        return "";
    return cfg_sound_system_name(
        atomic_load_explicit(&ctx->audio_system, memory_order_relaxed));
}

int ui_comm_get_audio_subsystems(char *names, size_t names_len)
{
    int subsystems[8];
    int n = audioio_available_subsystems(subsystems, 8);

    if (!names || names_len == 0)
        return n;

    size_t off = 0;
    for (int i = 0; i < n; i++)
    {
        int w = snprintf(names + off, names_len - off, "%s%s",
                         i ? " " : "", cfg_sound_system_name(subsystems[i]));
        if (w < 0 || (size_t)w >= names_len - off)
            break;
        off += (size_t)w;
    }
    names[off] = '\0';
    return n;
}

void ui_comm_preload_radio_list(void)
{
#ifdef HAVE_HAMLIB
    preload_radio_list();
#endif
}

/* Gather everything the UI shows into one typed snapshot.  This is the only
 * place that reads the engine for status; the websocket JSON and the embedded
 * UI both render THIS struct, so the two views cannot drift apart. */
static void ui_gather_status(ui_ctx_t *ctx, ui_status_t *out)
{
    memset(out, 0, sizeof(*out));

    arq_runtime_snapshot_t snap;
    int have_snap = arq_get_runtime_snapshot(&snap);

    char my_call[CALLSIGN_MAX_SIZE], src_call[CALLSIGN_MAX_SIZE], dst_call[CALLSIGN_MAX_SIZE];
    arq_conn_get_calls(my_call, src_call, dst_call, CALLSIGN_MAX_SIZE);

    /* src_addr/dst_addr follow the TNC convention (initiator/target):
     *   ISS (caller):   src = self,   dst = remote
     *   IRS (receiver): src = remote, dst = self
     * The peer is whichever is not us. */
    const char *dest_call = (dst_call[0] != '\0' && strcmp(dst_call, my_call) != 0)
                            ? dst_call : src_call;

    snprintf(out->user_callsign, sizeof(out->user_callsign), "%s", my_call);
    snprintf(out->dest_callsign, sizeof(out->dest_callsign), "%s", dest_call);

    out->bitrate_bps = (int)tnc_get_last_bitrate_bps();
    out->snr_db      = (double)tnc_get_last_snr();
    /* How the peer hears us: its last report in a carousel session (below),
     * with the rung it hears us on (peer_hears_mode). */
    out->peer_snr_valid = false;
    out->peer_snr_db    = UI_SNR_UNKNOWN_DB;

    if (have_snap && snap.initialized)
    {
        out->transmitting      = (snap.trx == 1);
        out->sync              = snap.connected ? true : false;
        out->bytes_transmitted = (long)snap.tx_bytes;
        out->bytes_received    = (long)snap.rx_bytes;
        /* A carousel session names a direction's mode only once data went
         * that way: a station that only polls has no TX mode, whatever its
         * modem was last switched to. */
        int tx_mode = snap.in_carousel ? snap.car_tx_mode : snap.payload_mode;
        int rx_mode = snap.in_carousel ? snap.car_rx_mode : snap.peer_tx_mode;
        snprintf(out->arq_tx_mode, sizeof(out->arq_tx_mode), "%s", ui_arq_mode_name(tx_mode));
        snprintf(out->arq_rx_mode, sizeof(out->arq_rx_mode), "%s", ui_arq_mode_name(rx_mode));
        if (snap.in_carousel)
            snprintf(out->peer_hears_mode, sizeof(out->peer_hears_mode), "%s",
                     ui_arq_mode_name(snap.car_peer_mode));
        if (snap.in_carousel && snap.car_peer_snr_valid)
        {
            out->peer_snr_valid  = true;
            out->peer_snr_db     = (double)snap.car_peer_snr_db;
            out->peer_snr_age_ms = snap.car_peer_snr_age_ms;
        }
    }

    int ctl_status  = net_get_status(CTL_TCP_PORT);
    int data_status = net_get_status(DATA_TCP_PORT);
    out->client_tcp_connected =
        (ctl_status == NET_CONNECTED || data_status == NET_CONNECTED);

    float tx_gain_linear = modem_get_tx_gain();
    out->tx_gain_db   = (tx_gain_linear > 0.0f) ? 20.0f * log10f(tx_gain_linear) : -120.0f;
    out->tx_peak_dbfs = modem_get_tx_peak_dbfs();
    out->freq_offset_valid = modem_get_rx_freq_offset(&out->freq_offset_hz,
                                                      &out->freq_offset_age_ms);

    out->waterfall_enabled = ctx->waterfall_enabled ? true : false;
    out->answer_bw500 = atomic_load(&arq_answer_bw500) != 0;

    /* The broadcast plane: listen mode, what holds the modem, the carousel. */
    {
        int mode = modem_get_listen_mode();
        out->listen_mode = -1;
        out->listen_mode_name[0] = '\0';
        for (int i = 0; i < mercury_cli_mode_count(); i++)
            if (freedv_modes[i] == mode)
            {
                out->listen_mode = i;
                snprintf(out->listen_mode_name, sizeof(out->listen_mode_name), "%s",
                         freedv_mode_names[i]);
                break;
            }
        bcast_car_status_t car;
        bcast_carousel_get(&car);
        snprintf(out->busy, sizeof(out->busy), "%s",
                 arq_session_active() ? "arq" : car.state == BCAST_CAR_SENDING ? "broadcast" : "");
        snprintf(out->bcast_state, sizeof(out->bcast_state), "%s", bcast_car_state_name(car.state));
        out->bcast_cycle = car.cycle;
        out->bcast_cycles_total = car.cycles_total;
        out->bcast_frames_sent = car.frames_sent;
    }

    /* Audio health.  A card that cannot be opened, or that negotiates a rate
     * the modem cannot use, kills only its own thread -- mercury stays up so
     * the operator can pick a different device.  That is the right behaviour,
     * but it means this status is the ONLY place the failure becomes visible:
     * without it the UI shows a perfectly healthy station that happens to hear
     * nothing. */
    out->audio_ok = audioio_health_ok(out->audio_error, sizeof(out->audio_error));

    out->hl2_valid = atomic_load_explicit(&ctx->audio_system, memory_order_relaxed) ==
                     AUDIO_SUBSYSTEM_HL2;
    if (out->hl2_valid)
    {
        audioio_hl2_settings hl2;
        audioio_hl2_get(&hl2);
        out->hl2_frequency_hz = hl2.frequency_hz;
        out->hl2_rx_gain_db = hl2.rx_gain_db;
        out->hl2_tx_drive = hl2.tx_drive;
        out->hl2_pa = hl2.pa;
    }

    bool allow_frequency_poll = !(have_snap && snap.initialized &&
                                  (snap.connected || snap.trx == 1));
    out->radio_frequency_valid =
        radio_io_get_frequency(allow_frequency_poll, &out->radio_frequency_hz,
                               &out->radio_frequency_age_ms);
}

/* Copy the latest gathered status out for the embedded UI.  Returns false
 * until the publisher has produced its first snapshot. */
bool ui_comm_get_status(ui_status_t *out)
{
    if (!out)
        return false;
    pthread_mutex_lock(&g_status_lock);
    bool ok = g_status_valid;
    if (ok)
        *out = g_status;
    pthread_mutex_unlock(&g_status_lock);
    return ok;
}

void *ui_publisher_thread(void *arg)
{
    ui_ctx_t *ctx = (ui_ctx_t *)arg;

    HLOGI(UI_LOG_TAG, "Publisher started - sending status every %dms",
           UI_PUBLISH_INTERVAL_US / 1000);

    while (!mercury_stop && atomic_load_explicit(&ctx->pub_run, memory_order_acquire))
    {
        /* One gather, published two ways: struct to the embedded UI, JSON to
         * remote clients. */
        ui_status_t st;
        ui_gather_status(ctx, &st);

        pthread_mutex_lock(&g_status_lock);
        g_status       = st;
        g_status_valid = true;
        pthread_mutex_unlock(&g_status_lock);

        int    bitrate       = st.bitrate_bps;
        double snr           = st.snr_db;
        int    sync          = st.sync ? 1 : 0;
        modem_direction_t dir = st.transmitting ? DIR_TX : DIR_RX;
        int    tcp_connected = st.client_tcp_connected ? 1 : 0;
        long   bytes_tx      = st.bytes_transmitted;
        long   bytes_rx      = st.bytes_received;
        const char *user_call = st.user_callsign;
        const char *dest_call = st.dest_callsign;

        // --- Log only if something meaningful changed ---
        if (bitrate != ctx->last_sent_status.bitrate ||
            snr != ctx->last_sent_status.snr ||
            sync != ctx->last_sent_status.sync ||
            dir != ctx->last_sent_status.dir ||
            tcp_connected != ctx->last_sent_status.client_tcp_connected ||
            bytes_tx != ctx->last_sent_status.bytes_transmitted ||
            bytes_rx != ctx->last_sent_status.bytes_received ||
            (user_call && strcmp(user_call, ctx->last_sent_status.user_callsign) != 0) ||
            (dest_call && strcmp(dest_call, ctx->last_sent_status.dest_callsign) != 0))
        {
            HLOGD(UI_LOG_TAG, "Status changed: bitrate=%d snr=%.1f sync=%d dir=%d tcp=%d tx=%ld rx=%ld call=%s dest=%s",
                  bitrate, snr, sync, dir, tcp_connected, bytes_tx, bytes_rx,
                  user_call ? user_call : "", dest_call ? dest_call : "");
            
            // update last sent status
            ctx->last_sent_status.bitrate = bitrate;
            ctx->last_sent_status.snr = snr;
            ctx->last_sent_status.sync = sync;
            ctx->last_sent_status.dir = dir;
            ctx->last_sent_status.client_tcp_connected = tcp_connected;
            ctx->last_sent_status.bytes_transmitted = bytes_tx;
            ctx->last_sent_status.bytes_received = bytes_rx;
            if (user_call) strncpy(ctx->last_sent_status.user_callsign, user_call, sizeof(ctx->last_sent_status.user_callsign)-1);
            if (dest_call) strncpy(ctx->last_sent_status.dest_callsign, dest_call, sizeof(ctx->last_sent_status.dest_callsign)-1);
        }

        // --- Render the same snapshot as JSON for remote clients ---
        {
            char buf[4096];
            if (ui_status_to_json(&st, buf, sizeof(buf)) > 0)
                ui_transport_broadcast_json(buf);
        }

        // --- Send capture/playback device lists and input channel when a new UI client connects ---
        if (atomic_exchange_explicit(&ctx->soundcard_list_pending, 0, memory_order_acq_rel))
        {
            /* Same enumerator the embedded UI calls, rendered as JSON.
             * devs[] and the JSON scratch go on the heap: 32 ui_device_t is
             * 16 KB and buf another 18 KB, which is far too much for a thread
             * stack that is 512 KB by default on macOS. */
            ui_device_t *devs = malloc(sizeof(*devs) * 32);
            /* Big enough that 32 rows cannot overflow it even at the widest
             * name and id the struct allows, plus the JSON scaffolding.  It
             * used to be 8 KB, which was comfortable only while names were
             * short: ui_devices_disambiguate() appends the id to any name two
             * devices share, and ui_device_list_to_json() refuses to emit
             * truncated JSON — so an overflow does not corrupt the list, it
             * silently publishes no list at all. */
            const size_t json_cap = 32 * (UI_DEV_NAME_MAX + UI_DEV_ID_MAX + 32) + 256;
            char *buf = malloc(json_cap);
            char sel[UI_DEV_ID_MAX];

            if (devs && buf)
            {
                int cap_count = ui_comm_get_audio_devices(UI_DEV_CAPTURE, devs, 32, sel, sizeof(sel));
                if (cap_count > 0)
                {
                    if (ui_device_list_to_json("capture_dev_list", devs, cap_count, sel, buf, json_cap) > 0)
                        ui_transport_broadcast_json(buf);
                    else
                        HLOGW(UI_LOG_TAG, "capture device list did not fit its JSON buffer "
                                          "(%d devices) — not published", cap_count);
                }

                int pb_count = ui_comm_get_audio_devices(UI_DEV_PLAYBACK, devs, 32, sel, sizeof(sel));
                if (pb_count > 0)
                {
                    if (ui_device_list_to_json("playback_dev_list", devs, pb_count, sel, buf, json_cap) > 0)
                        ui_transport_broadcast_json(buf);
                    else
                        HLOGW(UI_LOG_TAG, "playback device list did not fit its JSON buffer "
                                          "(%d devices) — not published", pb_count);
                }
            }
            else
            {
                HLOGE(UI_LOG_TAG, "out of memory building the audio device list");
            }
            free(devs);
            free(buf);

            // Input channel selection
            const char *ch_str;
            switch (ctx->rx_input_channel) {
                case 1:  ch_str = "right"; break;
                case 2:  ch_str = "stereo"; break;
                default: ch_str = "left"; break;
            }
            char ch_buf[256];
            snprintf(ch_buf, sizeof(ch_buf),
                "{\"type\":\"input_channel\",\"selected\":\"%s\","
                "\"list\":[\"left\",\"right\",\"stereo\"]}", ch_str);
            ui_transport_broadcast_json(ch_buf);

            // Audio subsystem selection.  The list is the set of subsystems
            // this build actually compiled in; a single-entry list means the
            // backend is fixed and the UI can hide a selector it cannot act on.
            const char *audio_sys = cfg_sound_system_name(
                atomic_load_explicit(&ctx->audio_system, memory_order_relaxed));
            int  subsystems[8];
            int  n_subsys = audioio_available_subsystems(subsystems, 8);
            char as_buf[256];
            int  pos = snprintf(as_buf, sizeof(as_buf),
                "{\"type\":\"audio_system\",\"selected\":\"%s\",\"list\":[",
                audio_sys);
            for (int i = 0; i < n_subsys && pos < (int)sizeof(as_buf) - 16; i++)
                pos += snprintf(as_buf + pos, sizeof(as_buf) - pos, "%s\"%s\"",
                                i ? "," : "", cfg_sound_system_name(subsystems[i]));
            if (pos < (int)sizeof(as_buf) - 4)
                pos += snprintf(as_buf + pos, sizeof(as_buf) - pos, "]}");
            ui_transport_broadcast_json(as_buf);
        }

        // --- Send PTT/Hamlib choices at startup and after config changes ---
        if (atomic_exchange_explicit(&ctx->radio_list_pending, 0, memory_order_acq_rel))
        {
            /* Same enumerator the embedded UI calls (hamlib's list is long, so
             * this one is heap-allocated), rendered as JSON. */
            const int   max_radios = 513;          /* 512 rigs + "None" */
            ui_device_t *radios = malloc(sizeof(*radios) * max_radios);
            char        *buf    = malloc(65536);
            if (!radios || !buf)
            {
                HLOGE(UI_LOG_TAG, "Failed to allocate radio list buffers");
                free(radios);
                free(buf);
            }
            else
            {
                char sel[16] = "", dev_path[512] = "", ptt_method[32] = "none";
                char ptt_line[16] = "rts", ptt_invert[16] = "none";
                int  serial_speed = 0, cm108_gpio = PTT_CM108_GPIO_DEFAULT;
                ptt_config_t current_ptt;
                char gpio_chip_json[PTT_DEVICE_PATH_MAX * 6 + 1];
                memset(&current_ptt, 0, sizeof(current_ptt));
                radio_io_get_config(&current_ptt);

                if (!ui_json_escape_string(current_ptt.gpio_chip,
                                           gpio_chip_json,
                                           sizeof(gpio_chip_json))) {
                    HLOGE(UI_LOG_TAG, "Failed to escape GPIO chip path for JSON");
                    gpio_chip_json[0] = '\0';
                }

                int  count = ui_comm_get_radio_list(radios, max_radios, sel, sizeof(sel),
                                                    dev_path, sizeof(dev_path), &serial_speed,
                                                    ptt_method, sizeof(ptt_method),
                                                    ptt_line, sizeof(ptt_line),
                                                    ptt_invert, sizeof(ptt_invert),
                                                    &cm108_gpio);
                if (count > 0)
                {
                    /* radio_list carries PTT-specific state no other list has,
                     * so it gets the shared body plus its own preamble. */
                    int pos = snprintf(buf, 65536,
                        "{\"type\":\"radio_list\",\"selected\":\"%s\",\"device_path\":\"%s\","
                        "\"serial_speed\":%d,\"ptt_method\":\"%s\","
                        "\"ptt_line\":\"%s\",\"ptt_invert\":\"%s\","
                        "\"cm108_gpio\":%d,"
                        "\"gpio_chip\":\"%s\",\"gpio_line\":%u,\"gpio_invert\":%s,"
                        "\"list\":[",
                        sel, dev_path, serial_speed, ptt_method, ptt_line,
                        ptt_invert, cm108_gpio,
                        gpio_chip_json, current_ptt.gpio_line,
                        current_ptt.gpio_invert ? "true" : "false");
                    for (int i2 = 0; i2 < count && pos < 65536 - 160; i2++)
                        pos += snprintf(buf + pos, 65536 - pos, "%s{\"name\":\"%s\",\"id\":\"%s\"}",
                                        i2 ? "," : "", radios[i2].name, radios[i2].id);
                    pos += snprintf(buf + pos, 65536 - pos, "]}");
                    ui_transport_broadcast_json(buf);
                }
                free(radios);
                free(buf);
            }
        }

        // --- Send persisted chat history when a new UI client connects ---
        if (atomic_exchange_explicit(&ctx->history_pending, 0, memory_order_acq_rel))
        {
            size_t count = 0, snap_len = 0;
            char *snap = msg_store_snapshot(&count, &snap_len);
            bool owned = (snap != NULL);

            /* Wrap the newline-delimited JSONL snapshot in a single
             * {"type":"history","messages":[...]} frame (each snapshot line is
             * already a complete JSON object).  An empty ring yields a NULL
             * snapshot, so pass an empty buffer with count 0. */
            char *buf = ui_history_frame_build(owned ? snap : "", count, snap_len);
            if (buf)
            {
                ui_transport_broadcast_json(buf);
                free(buf);
            }
            else
            {
                HLOGE(UI_LOG_TAG, "out of memory building the history frame");
            }

            if (owned)
                free(snap);
        }

        /* Sleep in slices so ui_comm_shutdown()'s join returns promptly. */
        for (int s = 0; s < 10 && !mercury_stop &&
                        atomic_load_explicit(&ctx->pub_run, memory_order_acquire); s++)
            hermes_usleep(UI_PUBLISH_INTERVAL_US / 10);
    }

    HLOGI(UI_LOG_TAG, "Publisher shutting down");
    return NULL;
}

// ---------------- SPECTRUM PUBLISHER THREAD ----------------
// Sends FFT spectrum data to the UI at ~20 fps (50 ms interval),
// decoupled from the slower status publisher (500 ms).

void *spectrum_publisher_thread(void *arg)
{
    ui_ctx_t *ctx = (ui_ctx_t *)arg;

    HLOGI(UI_LOG_TAG, "Spectrum publisher started - sending spectrum every %d ms via WebSocket",
          SPECTRUM_PUBLISH_INTERVAL_US / 1000);

    uint64_t last_seq = 0;

    while (!mercury_stop && atomic_load_explicit(&ctx->spec_run, memory_order_relaxed))
    {
        float spec_dB[MODEM_STATS_NSPEC];
        uint64_t seq = 0;
        int sr = modem_get_rx_spectrum_seq(spec_dB, MODEM_STATS_NSPEC, &seq);
        /* Skip frames already sent: the read no longer consumes, so this
         * thread and any embedded UI each see every frame. */
        if (sr > 0 && seq != last_seq)
        {
            last_seq = seq;
            // Build binary spectrum frame: magic(4) + fft_size(2) + sample_rate(2) + floats
            uint8_t frame[8 + MODEM_STATS_NSPEC * sizeof(float)];
            uint16_t fft_size = (uint16_t)MODEM_STATS_NSPEC;
            uint16_t sample_rate = (uint16_t)sr;
            /* All fields are little-endian on the wire for compatibility with mercury-qt */
#define SPECTRUM_MAGIC 0x4D435259U
            frame[0] = (uint8_t)( SPECTRUM_MAGIC        & 0xFF);
            frame[1] = (uint8_t)((SPECTRUM_MAGIC >>  8) & 0xFF);
            frame[2] = (uint8_t)((SPECTRUM_MAGIC >> 16) & 0xFF);
            frame[3] = (uint8_t)((SPECTRUM_MAGIC >> 24) & 0xFF);
#undef SPECTRUM_MAGIC
            frame[4] = (uint8_t)(fft_size & 0xFF);
            frame[5] = (uint8_t)((fft_size >> 8) & 0xFF);
            frame[6] = (uint8_t)(sample_rate & 0xFF);
            frame[7] = (uint8_t)((sample_rate >> 8) & 0xFF);
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
            for (int _i = 0; _i < MODEM_STATS_NSPEC; _i++) {
                uint32_t _w;
                memcpy(&_w, &spec_dB[_i], 4);
                _w = ((_w >> 24) & 0xFF) | ((_w >> 8) & 0xFF00) |
                     ((_w & 0xFF00) << 8) | ((_w & 0xFF) << 24);
                memcpy(frame + 8 + _i * 4, &_w, 4);
            }
#else
            memcpy(frame + 8, spec_dB, MODEM_STATS_NSPEC * sizeof(float));
#endif
            ui_transport_broadcast_binary(frame, 8 + MODEM_STATS_NSPEC * sizeof(float));
        }

        hermes_usleep(SPECTRUM_PUBLISH_INTERVAL_US);
    }

    HLOGI(UI_LOG_TAG, "Spectrum publisher shutting down");
    return NULL;
}

/* Command entry point for the embedded UI: builds the same ws_command_t the
 * websocket path builds, then runs the shared handler. */
int ui_comm_command(const char *command, const char *value,
                    const char *value2, const char *value3,
                    const char *value4, const char *value5,
                    const char *value6, const char *value7)
{
    ui_ctx_t *ctx = g_ui_ctx;
    if (!ctx || !command)
        return -1;

    ws_command_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    snprintf(cmd.command, sizeof(cmd.command), "%s", command);
    if (value)  snprintf(cmd.value,  sizeof(cmd.value),  "%s", value);
    if (value2) snprintf(cmd.value2, sizeof(cmd.value2), "%s", value2);
    if (value3) snprintf(cmd.value3, sizeof(cmd.value3), "%s", value3);
    if (value4) snprintf(cmd.value4, sizeof(cmd.value4), "%s", value4);
    if (value5) snprintf(cmd.value5, sizeof(cmd.value5), "%s", value5);
    if (value6) snprintf(cmd.value6, sizeof(cmd.value6), "%s", value6);
    if (value7) snprintf(cmd.value7, sizeof(cmd.value7), "%s", value7);

    return ui_comm_handle_command(ctx, &cmd);
}

// ---------------- HIGH-LEVEL INIT / SHUTDOWN ----------------

int ui_comm_init(ui_ctx_t *ctx, uint16_t ws_port, bool tls_enabled,
                 int waterfall_enabled, int audio_system,
                 const char *selected_capture, const char *selected_playback,
                 int rx_input_channel,
                 const mercury_config *initial_cfg, const char *cfg_path)
{
    g_ui_ctx = ctx;

    memset(ctx, 0, sizeof(*ctx));

    pthread_mutex_init(&ctx->cfg_mutex, NULL);

    ctx->waterfall_enabled = waterfall_enabled;
    atomic_store_explicit(&ctx->audio_system, audio_system, memory_order_relaxed);
    ctx->rx_input_channel = rx_input_channel;
    ctx->ws_port = ws_port;
    ctx->tls_enabled = tls_enabled;
    if (selected_capture)
    {
        strncpy(ctx->selected_capture_dev, selected_capture, sizeof(ctx->selected_capture_dev) - 1);
        ctx->selected_capture_dev[sizeof(ctx->selected_capture_dev) - 1] = '\0';
    }
    else
        ctx->selected_capture_dev[0] = '\0';
    if (selected_playback)
    {
        strncpy(ctx->selected_playback_dev, selected_playback, sizeof(ctx->selected_playback_dev) - 1);
        ctx->selected_playback_dev[sizeof(ctx->selected_playback_dev) - 1] = '\0';
    }
    else
        ctx->selected_playback_dev[0] = '\0';

    // Store config snapshot and path for persisting UI changes
    if (initial_cfg)
        ctx->cfg = *initial_cfg;
    else
        cfg_set_defaults(&ctx->cfg);
    ctx->live_arq_tcp_base_port  = ctx->cfg.arq_tcp_base_port;
    ctx->live_broadcast_tcp_port = ctx->cfg.broadcast_tcp_port;
    if (cfg_path) {
        strncpy(ctx->cfg_path, cfg_path, sizeof(ctx->cfg_path) - 1);
        ctx->cfg_path[sizeof(ctx->cfg_path) - 1] = '\0';
    }

    // Initialize WebSocket server (bidirectional: status TX + command RX)
    // Serve static test page from websocket/web/ directory.
    // connect callback is registered before the server thread starts to avoid
    // a race on aarch64 where the callback ptr and data could be seen
    // out-of-order by the server thread.
    if (ui_transport_init(ws_port, tls_enabled,
                          initial_cfg ? initial_cfg->tls_cert : CFG_SSL_CERT,
                          initial_cfg ? initial_cfg->tls_key  : CFG_SSL_KEY,
                          ws_command_handler, ws_connect_handler, ctx) != 0) {
        HLOGE(UI_LOG_TAG, "Failed to init the UI transport (port %u)", ws_port);
        return -1;
    }
    HLOGI(UI_LOG_TAG, "UI transport ready");

    // Start publisher thread - periodic status broadcaster (via WebSocket).
    // Joinable, not detached: ui_comm_shutdown() joins it so it can never
    // outlive ctx (a caller may reuse or free ctx right after shutdown).
    atomic_store_explicit(&ctx->pub_run, true, memory_order_release);
    if (pthread_create(&ctx->pub_tid, NULL, ui_publisher_thread, ctx) != 0) {
        atomic_store_explicit(&ctx->pub_run, false, memory_order_release);
        HLOGE(UI_LOG_TAG, "pthread_create(pub) failed: %s", strerror(errno));
        ui_transport_shutdown();
        return -1;
    }
    ctx->pub_started = true;
    HLOGI(UI_LOG_TAG, "Publisher thread started");

    if (waterfall_enabled) {
        // Start spectrum publisher thread - high-rate FFT/waterfall broadcaster (via WebSocket)
        atomic_store_explicit(&ctx->spec_run, true, memory_order_relaxed);
        if (pthread_create(&ctx->spec_tid, NULL, spectrum_publisher_thread, ctx) != 0) {
            atomic_store_explicit(&ctx->spec_run, false, memory_order_relaxed);
            ctx->spec_tid = 0;
            HLOGE(UI_LOG_TAG, "pthread_create(spec) failed: %s", strerror(errno));
            HLOGW(UI_LOG_TAG, "Spectrum publisher thread not started (waterfall may not update)");
        } else {
            HLOGI(UI_LOG_TAG, "Spectrum publisher thread started");
        }
    }

    return 0;
}

void ui_comm_shutdown(ui_ctx_t *ctx)
{
    g_ui_ctx = NULL;

    // Stop and join the spectrum publisher thread before the websocket server
    // goes down: it was made joinable for the runtime disable path, so leave
    // no joinable thread unjoined at teardown.  Take cfg_mutex so this cannot
    // race ui_comm_set_waterfall()'s disable path, which joins the same thread
    // under the same lock — two pthread_join calls on one tid is undefined
    // behaviour.  This closes the window the NOTE below describes.
    pthread_mutex_lock(&ctx->cfg_mutex);
    atomic_store_explicit(&ctx->spec_run, false, memory_order_relaxed);
    if (ctx->spec_tid != 0) {
        pthread_join(ctx->spec_tid, NULL);
        ctx->spec_tid = 0;
    }
    pthread_mutex_unlock(&ctx->cfg_mutex);

    // Stop and join the status publisher before the transport goes down: it
    // broadcasts through the transport and reads ctx on every pass.
    atomic_store_explicit(&ctx->pub_run, false, memory_order_release);
    if (ctx->pub_started) {
        pthread_join(ctx->pub_tid, NULL);
        ctx->pub_started = false;
    }

    ui_transport_shutdown();
    // NOTE: cfg_mutex is deliberately NOT destroyed.  ui_comm_set_waterfall
    // may have already read g_ui_ctx before the NULL above and could still
    // lock it, so destroying it here would race a live user.  The process is
    // exiting anyway.
    HLOGI(UI_LOG_TAG, "Shut down");
}
