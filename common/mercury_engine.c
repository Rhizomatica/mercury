/* Mercury Engine — shared init / teardown implementation
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <unistd.h>

#ifdef __linux__
#include <sched.h>
#endif

#ifdef _WIN32
#include <winsock2.h>
#endif

#include "freedv_api.h"
#include "arq.h"
#include "arq_events.h"
#include "arq_protocol.h"
#include "carousel.h"
#include "modem.h"
#include "modem_freedv.h"
#include "gw_beacon.h"
#include "station_id.h"
#include "broadcast.h"
#include "defines_modem.h"
#include "audioio/audioio.h"
#include "audioio/audio_fallback.h"
#include "audio_rt.h"
#include "tcp_interfaces.h"
#include "hermes_log.h"
#include "radio_io.h"
#include "cfg_utils.h"
#include "ui_communication.h"
#include "mercury_engine.h"
#include "arq_crypto.h"
#include "virtual_clock.h"
#include "message_store.h"
#include "mercury_version.h"

/* cfg_utils.h and arq.h each define their own callsign size; they must stay
 * equal or the config could hold a callsign longer than the ARQ slot it is
 * later copied into. */
_Static_assert(CFG_CALLSIGN_MAX_SIZE == CALLSIGN_MAX_SIZE,
               "CFG_CALLSIGN_MAX_SIZE must equal CALLSIGN_MAX_SIZE");

/* ---- shared globals ---- */
_Atomic bool mercury_stop = false;
static generic_modem_t g_modem;
static pthread_t g_radio_capture, g_radio_playback;
static int g_audio_system = -1;
static ui_ctx_t g_ui_ctx;
static mercury_config g_mcfg;
static bool g_initialized = false;
static bool g_keep_on_radio_fail = false;
static bool g_radio_init_failed = false;
static char g_input_dev[512];
static char g_output_dev[512];

void mercury_engine_set_keep_on_radio_fail(bool keep)
{
    g_keep_on_radio_fail = keep;
}

bool mercury_engine_radio_init_failed(void)
{
    return g_radio_init_failed;
}

static int apply_audio_defaults(int audio_system, char *input_dev, size_t in_size,
                                char *output_dev, size_t out_size)
{
    switch (audio_system)
    {
    case AUDIO_SUBSYSTEM_ALSA:
        if (input_dev[0] == 0)  strcpy(input_dev, "default");
        if (output_dev[0] == 0) strcpy(output_dev, "default");
        break;
    case AUDIO_SUBSYSTEM_PULSE:
    case AUDIO_SUBSYSTEM_WASAPI:
    case AUDIO_SUBSYSTEM_DSOUND:
        break;
    case AUDIO_SUBSYSTEM_OSS:
        /* Left empty on purpose: /dev/dsp is a single node and is often
         * playback-only, so it cannot serve both directions.  audioio's
         * resolve_device_string() picks the first device enumerated for each
         * direction, and ffaudio still falls back to /dev/dsp if OSS reports
         * no devices at all. */
        break;
    default:
        break;
    }
    return 0;
}

#define AUDIO_AUTO_PROBE_TIMEOUT_MS 3000

typedef struct {
    int    rx_input_channel;
    bool   initialized;
    bool   fatal_init_err;
    size_t attempt;
    size_t total;
} audio_probe_ctx_t;

static int engine_try_audio_subsystem(int subsys, char *err_buf, size_t err_sz, void *ctx_ptr)
{
    audio_probe_ctx_t *p = (audio_probe_ctx_t *)ctx_ptr;
    size_t idx = p->attempt++;
    char cap_dev[sizeof(g_input_dev)] = "";
    char play_dev[sizeof(g_output_dev)] = "";
    apply_audio_defaults(subsys, cap_dev, sizeof(cap_dev), play_dev, sizeof(play_dev));

    int rc;
    if (!p->initialized)
    {
        rc = audioio_init_internal(cap_dev, play_dev, subsys,
                                   p->rx_input_channel,
                                   &g_radio_capture, &g_radio_playback);
        if (rc != 0)
        {
            p->fatal_init_err = true;
            return -1;
        }
        p->initialized = true;
    }
    else
    {
        rc = audioio_restart(cap_dev, play_dev, subsys, p->rx_input_channel);
        if (rc != 0)
        {
            snprintf(err_buf, err_sz, "restart failed");
            return -1;
        }
    }

    int health = audioio_wait_healthy(AUDIO_AUTO_PROBE_TIMEOUT_MS);
    if (health == 0)
    {
        g_audio_system = subsys;
        snprintf(g_input_dev, sizeof(g_input_dev), "%s", cap_dev);
        snprintf(g_output_dev, sizeof(g_output_dev), "%s", play_dev);
        if (idx > 0)
            HLOGW("engine", "Default audio subsystem failed; fell back to %s",
                  cfg_sound_system_name(subsys));
        else
            HLOGI("engine", "Audio subsystem %s started",
                  cfg_sound_system_name(subsys));
        return 0;
    }

    if (health == -2)
    {
        snprintf(err_buf, err_sz, "timed out after %d ms", AUDIO_AUTO_PROBE_TIMEOUT_MS);
    }
    else
    {
        /* Match the 256-byte reason buffers in audioio.c so a long
         * backend reason is not truncated on its way into err_buf. */
        char why[256] = "";
        audioio_health_reason(why, sizeof(why));
        snprintf(err_buf, err_sz, "%s", why[0] ? why : "failed to start");
    }
    if (idx + 1 < p->total)
        HLOGW("engine", "Audio subsystem %s failed (%s); trying next alternative",
              cfg_sound_system_name(subsys), err_buf);
    return (health == -2) ? -2 : -1;
}

/* Payload bit rate of the running modem, in bits/s: the bytes a frame carries
 * over the time that frame occupies the air.  Derived from the modem itself so
 * it reflects the mode actually in use. */
int mercury_engine_modem_bitrate(void)
{
    /* Asked through the backend rather than a freedv handle, so it answers for
     * whichever backend is active -- MFSK is not a freedv mode. */
    const modem_backend_t *be = g_modem.codec.be;
    void *ctx = g_modem.codec.ctx;
    if (!be || !ctx || !be->n_tx_samples || !be->sample_rate) return 0;

    int nsam = be->n_tx_samples(ctx);
    int fs   = be->sample_rate(ctx);
    if (nsam <= 0 || fs <= 0) return 0;
    double secs = (double)nsam / (double)fs;
    return (int)((double)g_modem.payload_bytes_per_modem_frame * 8.0 / secs + 0.5);
}

/* Occupied bandwidth of the running modem in Hz, or 0 when the backend cannot
 * say -- reporting nothing is better than reporting a figure nobody measured. */
int mercury_engine_modem_bandwidth_hz(void)
{
    const modem_backend_t *be = g_modem.codec.be;
    void *ctx = g_modem.codec.ctx;
    if (!be || !ctx || !be->bandwidth_hz) return 0;
    return be->bandwidth_hz(ctx);
}

/* Test hook: MERCURY_TEST_SHUTDOWN_STALL_MS holds an orderly shutdown open
 * for that long.  An orderly stop now takes a fraction of a second even
 * mid-frame, so without this nothing could land a second signal inside one,
 * and the forced-exit path (second signal: unkey, then exit) would go untested
 * (tests/integration, TestMercuryTxTestForcedExitUnkeysFirst).  Unset in
 * normal use. */
static void test_shutdown_stall(void)
{
    const char *v = getenv("MERCURY_TEST_SHUTDOWN_STALL_MS");
    long ms = v ? strtol(v, NULL, 10) : 0;
    for (; ms > 0; ms -= 10)
        hermes_usleep(10000);
}

/* The engine started the logger (mercury_engine_init), and so stops it. */
static bool g_engine_owns_log = false;
static void engine_log_shutdown(void)
{
    if (g_engine_owns_log)
        hermes_log_shutdown();
    g_engine_owns_log = false;
}

int mercury_engine_init(const mercury_config *cfg,
                        const char *config_path,
                        const char *log_path,
                        bool log_jsonl,
                        int startup_mode,
                        int test_mode)
{
    if (g_initialized) return 0;

    mercury_stop = false;

    memcpy(&g_mcfg, cfg, sizeof(mercury_config));

#ifdef _WIN32
    {
        WSADATA wsa_data;
        if (WSAStartup(MAKEWORD(2, 2), &wsa_data) != 0)
        {
            fprintf(stderr, "mercury_engine: WSAStartup failed\n");
            return -1;
        }
    }
#endif

    int  audio_system    = cfg->sound_system;
    bool ui_enabled       = cfg->ui_enabled;
    uint16_t ui_port      = cfg->ui_port ? cfg->ui_port : 10000;
    bool tls_enabled      = cfg->tls_enabled;
    bool waterfall_enabled = cfg->waterfall_enabled;
    ptt_config_t ptt_config = cfg->ptt;
    int  freedv_verbosity   = cfg->freedv_verbosity;
    int  base_tcp_port      = cfg->arq_tcp_base_port;
    int  broadcast_port     = cfg->broadcast_tcp_port;
    /* An unset or corrupt value here resolves to 0, which makes the control
     * listener bind an ephemeral port and the data listener bind port 1 — a
     * privileged port a normal user cannot open, so the modem tears itself
     * down.  Treat any unusable value as "use the default".
     *
     * Remember what was asked for so the substitution can be reported once the
     * logger exists (a few lines below).  Doing it silently is how #200 became
     * hard to diagnose in the first place: the host connects to the configured
     * port, finds nothing there, and the log says only that Mercury is
     * listening somewhere else. */
    const int requested_base_tcp_port  = base_tcp_port;
    const int requested_broadcast_port = broadcast_port;
    if (base_tcp_port < 1 || base_tcp_port > 65534)
        base_tcp_port = DEFAULT_ARQ_PORT;
    if (broadcast_port < 1 || broadcast_port > 65535)
        broadcast_port = DEFAULT_BROADCAST_PORT;
    bool verbose            = cfg->verbose;

    snprintf(g_input_dev,  sizeof(g_input_dev),  "%s", cfg->input_device);
    snprintf(g_output_dev, sizeof(g_output_dev), "%s", cfg->output_device);
    audioio_set_saved_device_names(cfg->input_device_name, cfg->output_device_name);
    audioio_set_pulse_keepalive(cfg->pulse_keepalive);

    int rx_input_channel = cfg->capture_channel;

    /* ---- ARQ tuning ---- */
    arq_set_disconnect_drain_timeout_s(cfg->disconnect_drain_timeout_s);
    arq_set_retry_stagger_ms(cfg->retry_stagger_ms);
    arq_protocol_set_silence_fallback_s(cfg->silence_fallback_s);
    arq_protocol_set_call_max_s(cfg->call_max_s);
    arq_protocol_set_call_mfsk500(cfg->call_mfsk500);
    arq_protocol_set_call_scanning(cfg->call_scanning);
    arq_protocol_set_short_connect(cfg->short_connect);
    arq_protocol_set_answer_bw500(cfg->answer_bw500);
    car_set_rung7(cfg->rung7);
    car_set_steady_climb(cfg->steady_climb);
    car_set_deaf_mfsk_keep(cfg->deaf_mfsk_keep);
    arq_set_tx_mfsk_only(cfg->mfsk_tx_only);
    arq_set_max_keydown_s(cfg->max_keydown_s);
    {
        station_id_mode_t sid = STATION_ID_MODE_DEFAULT;
        (void)station_id_mode_from_name(cfg->station_id, &sid);   /* checked by cfg_read */
        arq_station_id_configure((int)sid);
    }
    modem_set_tx_gain(powf(10.0f, cfg->tx_gain_db / 20.0f));
    modem_set_tx_delay_ms(cfg->tx_delay_ms);
    modem_set_rx_notch(cfg->rx_notch);
    modem_set_rx_blanker(cfg->rx_blanker);
    modem_set_diversity(cfg->div_enabled, cfg->div_udp_bind, cfg->div_udp_port,
                        cfg->div_rate, cfg->div_channels, cfg->div_delay_ms);
    modem_set_diversity_rtp(!strcmp(cfg->div_input, "rtp"), cfg->div_rtp_group,
                            cfg->div_rtp_iface, cfg->div_rtp_port, cfg->div_rtp_ssrc);
    modem_freedv_set_early_stop(cfg->rx_early_stop ? 1 : 0);
    modem_freedv_set_acq_fold(cfg->rx_acq_fold ? 1 : 0);
    audio_rt_set_priority(cfg->rt_priority);
    modem_set_busy_cfg((float)cfg->busy_threshold_db,
                       (float)cfg->busy_hysteresis_db,
                       (uint32_t)cfg->busy_on_debounce_ms,
                       (uint32_t)cfg->busy_hang_ms);
    modem_set_busy_detect_enabled(cfg->busy_detect);
    modem_set_busy_reseed_on_hop(cfg->busy_reseed_on_hop);
    uint64_t beacon_services = 0;
    bool beacon_services_ok =
        gw_beacon_services_parse(cfg->beacon_services, &beacon_services) == 0;
    gw_beacon_configure(cfg->beacon_enabled, cfg->beacon_interval_s,
                        cfg->beacon_grid, cfg->beacon_frequency_hz,
                        beacon_services_ok ? beacon_services : 0);

    /* ---- pick audio subsystem ---- */
    bool auto_probe = audio_fallback_should_probe(audio_system,
                                                  cfg->input_device,
                                                  cfg->output_device);
    g_audio_system = audio_system;
    if (g_audio_system == -1)
        g_audio_system = audioio_pick_default_subsystem();

    if (!auto_probe)
        apply_audio_defaults(g_audio_system, g_input_dev, sizeof(g_input_dev),
                             g_output_dev, sizeof(g_output_dev));

    /* -x sock is the virtual-clock lockstep bench transport: switch the
     * process time base BEFORE any modem/ARQ thread starts, so every
     * time_now_ms() read in this run sees a single (virtual) clock. */
    if (g_audio_system == AUDIO_SUBSYSTEM_SOCK)
        virtual_clock_enable(VIRTUAL_CLOCK_EPOCH_MS);

    /* ---- logging ---- */
    /* A host that runs the logger itself (hermes-radio-daemon: hermes_log_init
     * first thing in main, then its own level and file) keeps it: the engine
     * sets the level and the file, and stops the logger, only when it started
     * it.  Before, mercury_init overrode the host's settings and the shutdown
     * stopped the host's logger under it, losing its last lines. */
    int log_rc = hermes_log_init(1024);
    g_engine_owns_log = (log_rc == 0);
    if (log_rc == 0)
    {
        hermes_log_set_utc(cfg->log_utc);
        hermes_log_set_max_bytes((unsigned long long)cfg->log_max_mb * 1024ULL * 1024ULL);
        hermes_log_set_daily(cfg->log_daily, cfg->log_keep_days);
        char build[64];
        snprintf(build, sizeof(build), "Mercury %s (git %.8s)", MERCURY_VERSION, GIT_HASH);
        hermes_log_set_build(build);
        hermes_log_level_t min_level = cfg->trace ? HERMES_LOG_LEVEL_TRACE
                                      : verbose ? HERMES_LOG_LEVEL_DEBUG
                                                : HERMES_LOG_LEVEL_INFO;
        hermes_log_set_level(min_level);
        if (log_path && log_path[0])
            hermes_log_set_file(log_path,
                                cfg->trace ? HERMES_LOG_LEVEL_TRACE
                                : verbose ? HERMES_LOG_LEVEL_DEBUG
                                          : HERMES_LOG_LEVEL_TIMING,
                                log_jsonl);
        HLOGI("engine", "Logger initialised (min_level=%s)",
              cfg->trace ? "TRACE" : verbose ? "DEBUG" : "INFO");
        /* Testers' logs are often all we get: say which build wrote them. */
        HLOGI("engine", "%s", build);
    }
    if (log_rc >= 0)
    {
        /* Report any port substitution now that there is somewhere to report
         * it.  Warned, not silent: a host told to use the configured port will
         * find nothing listening there. */
        if (requested_base_tcp_port != base_tcp_port)
            HLOGW("engine", "arq_tcp_base_port %d is unusable (need 1..65534 — the "
                            "data port is base+1); using %d instead",
                  requested_base_tcp_port, base_tcp_port);
        if (requested_broadcast_port != broadcast_port)
            HLOGW("engine", "broadcast_tcp_port %d is unusable (need 1..65535); "
                            "using %d instead",
                  requested_broadcast_port, broadcast_port);
        /* Keys an older mercury.ini may still set, which do nothing now. */
        for (int k = 0; cfg_removed_key_name(k); k++)
            if (cfg->removed_keys & (1u << k))
                HLOGW("engine", "[arq] %s in the configuration file is no longer "
                                "used and is ignored; delete it", cfg_removed_key_name(k));
        /* What the file set, one line a key, and where the daemon differs
         * from it, now that there is somewhere for it to land.  With no file
         * to read (a missing one is already said loudly on stderr), only
         * what startup set: a flag, or the UI.  A run on the built-in
         * defaults alone logs nothing here. */
        cfg_log_settings((config_path && access(config_path, R_OK) == 0)
                             ? config_path : NULL,
                         cfg);
    }
    else
    {
        fprintf(stderr, "mercury_engine: async logger unavailable\n");
    }

    /* ---- ARQ payload compression (#506) ----
     * The host's COMPRESSION command decides (on until it says OFF), unless
     * the ini says off. */
    arq_compression_configure(strcmp(cfg->compression_mode, "off") != 0);

    /* ---- ARQ session encryption ----
     * Before any audio or radio is touched: an operator who configured
     * encryption and cannot have it (no libsodium, no readable station key)
     * gets a refusal to start, never a station quietly transmitting clear. */
    {
        arq_crypto_mode_t crypto_mode = ARQ_CRYPTO_OFF;

        if (arq_crypto_mode_from_name(cfg->crypto_mode, &crypto_mode) != 0 ||
            arq_crypto_configure(crypto_mode, cfg->crypto_key_file,
                                 cfg->crypto_peers_dir) != 0)
        {
            fprintf(stderr, "mercury_engine: [crypto] mode = %s cannot be honoured; "
                            "not starting\n", cfg->crypto_mode);
            hermes_log_shutdown();
            return -1;
        }
    }

    /* ---- audio I/O ---- */
    audioio_hl2_settings hl2 = {
        .frequency_hz = cfg->hl2_frequency_hz, .rx_gain_db = cfg->hl2_rx_gain_db,
        .tx_drive = cfg->hl2_tx_drive, .pa = cfg->hl2_pa,
    };
    audioio_hl2_set(&hl2);
    if (!audioio_rings_external(g_audio_system))
    {
        int candidates[8];
        bool probe_failed = false;
        int n_cand = auto_probe ? audioio_auto_subsystems(candidates, 8) : 0;
        if (auto_probe && n_cand > 1)
        {
            int chosen = g_audio_system;
            char summary[256] = "";
            audio_probe_ctx_t pctx = {
                .rx_input_channel = rx_input_channel,
                .initialized = false,
                .fatal_init_err = false,
                .attempt = 0,
                .total = (size_t)n_cand,
            };
            HLOGI("engine", "Probing local audio subsystems (auto, %d candidates)", n_cand);
            audioio_set_probing(true);
            int probe_rc = audio_fallback_select(candidates, n_cand,
                                                 engine_try_audio_subsystem, &pctx,
                                                 cfg_sound_system_name,
                                                 &chosen, summary, sizeof(summary));
            audioio_set_probing(false);
            if (probe_rc != 0)
            {
                probe_failed = true;
                if (pctx.fatal_init_err)
                {
                    fprintf(stderr, "mercury_engine: audio I/O init failed\n");
                    HLOGE("engine", "Audio I/O init failed: the engine is exiting");
                    engine_log_shutdown();
                    return -1;
                }
                g_audio_system = audioio_pick_default_subsystem();
                g_input_dev[0] = '\0';
                g_output_dev[0] = '\0';
                apply_audio_defaults(g_audio_system, g_input_dev, sizeof(g_input_dev),
                                     g_output_dev, sizeof(g_output_dev));
                HLOGE("engine", "%s", summary[0] ? summary : "all audio subsystems failed");
                audioio_abort_failed(summary);
            }
        }
        else
        {
            if (auto_probe)
                apply_audio_defaults(g_audio_system, g_input_dev, sizeof(g_input_dev),
                                     g_output_dev, sizeof(g_output_dev));
            HLOGI("engine", "Initialising audio I/O (subsystem=%d)", g_audio_system);
            if (audioio_init_internal(g_input_dev, g_output_dev, g_audio_system,
                                      rx_input_channel,
                                      &g_radio_capture, &g_radio_playback) != 0)
            {
                fprintf(stderr, "mercury_engine: audio I/O init failed\n");
                HLOGE("engine", "Audio I/O init failed: the engine is exiting");
                engine_log_shutdown();
                return -1;
            }
        }
        /* If startup resolution re-matched a moved device id (or resolved a
         * friendly name to its native id), propagate the live id to the UI
         * and g_mcfg so the selector shows the active device and subsequent
         * Apply/restarts do not send the stale id. */
        char resolved_cap[sizeof(g_input_dev)] = "";
        char resolved_play[sizeof(g_output_dev)] = "";
        audioio_get_resolved_devices(resolved_cap, sizeof(resolved_cap),
                                     resolved_play, sizeof(resolved_play));
        /* Not after a failed probe: audioio still holds the last candidate's
         * devices (e.g. the OSS node resolve_device_string() picked), which
         * must not be paired with the default subsystem shown in the UI. */
        if (!probe_failed && g_input_dev[0] != '\0' && resolved_cap[0] != '\0' &&
            strcmp(resolved_cap, g_input_dev) != 0)
            snprintf(g_input_dev, sizeof(g_input_dev), "%s", resolved_cap);
        if (!probe_failed && g_output_dev[0] != '\0' && resolved_play[0] != '\0' &&
            strcmp(resolved_play, g_output_dev) != 0)
            snprintf(g_output_dev, sizeof(g_output_dev), "%s", resolved_play);
    }

    /* ---- PTT I/O ---- */
    g_radio_init_failed = false;
    if (radio_io_init(&ptt_config) != 0)
    {
        g_radio_init_failed = true;
        if (!g_keep_on_radio_fail)
        {
            fprintf(stderr, "mercury_engine: radio init failed\n");
            HLOGE("engine", "Radio init failed: the engine is exiting");
            if (!audioio_rings_external(g_audio_system))
                audioio_deinit(&g_radio_capture, &g_radio_playback);
            engine_log_shutdown();
            return -1;
        }
        HLOGW("engine",
              "Radio init failed (method=%s, device=%s); continuing without PTT/CAT — check Settings -> Radio Config",
              cfg_ptt_method_name(ptt_config.method),
              ptt_config.device[0] ? ptt_config.device : "none");
    }

    /* ---- modem ---- */
    HLOGI("engine", "Initialising modem (mode=%d)", startup_mode);
    init_modem(&g_modem, startup_mode, 1, test_mode, freedv_verbosity);

    /* A TX/RX test runs inside init_modem() until a signal ends it; by then the
     * process is on its way out.  Stop here, orderly, rather than bring up ARQ
     * and the TCP listeners with shutdown already requested: they can refuse
     * to start, and init then reported a failure -- exit 1, no PTT shutdown --
     * for what was a clean stop.  radio_io_shutdown() leaves PTT released. */
    if (test_mode && mercury_stop)
    {
        test_shutdown_stall();
        shutdown_modem(&g_modem);
        if (!audioio_rings_external(g_audio_system))
            audioio_deinit(&g_radio_capture, &g_radio_playback);
        radio_io_shutdown();
        HLOGI("engine", "Test mode stopped");
        engine_log_shutdown();
        return 0;
    }

    modem_set_spectrum_enabled(ui_enabled && waterfall_enabled);

    tnc_set_intervals(cfg->tnc_keepalive_s, cfg->tnc_buffer_report_ms);
    tnc_set_absorb_idle_disconnect_s(cfg->tnc_absorb_idle_disconnect_s);

    /* ---- persistent message store ---- */
    if (cfg->store_enabled)
    {
        if (msg_store_init(cfg->store_path, cfg->store_max_messages) != 0)
            HLOGW("engine", "Message store init failed — chat history will not persist");
    }

    /* ---- ARQ ---- */
    if (arq_init(g_modem.payload_bytes_per_modem_frame, g_modem.mode) != EXIT_SUCCESS)
    {
        fprintf(stderr, "mercury_engine: ARQ init failed\n");
        HLOGE("engine", "ARQ init failed: the engine is exiting");
        mercury_stop = true;
        shutdown_modem(&g_modem);
        if (!audioio_rings_external(g_audio_system))
            audioio_deinit(&g_radio_capture, &g_radio_playback);
        engine_log_shutdown();
        return -1;
    }

    /* Install the configured default callsign (if any) before any client can
     * connect, so the UI shows it and CQ frames carry it on first keydown. */
    if (cfg->callsign[0])
        arq_set_callsign(cfg->callsign);

    /* ---- broadcast ---- */
    broadcast_run(&g_modem);

    /* ---- TCP interfaces ---- */
    tnc_set_bind_address(cfg->bind_address);
    HLOGI("engine", "Initialising TCP interfaces (arq=%d, bc=%d, bind=%s)", base_tcp_port, broadcast_port,
          cfg->bind_address[0] ? cfg->bind_address : "every interface");
    if (interfaces_init(base_tcp_port, broadcast_port,
                        g_modem.payload_bytes_per_modem_frame) != EXIT_SUCCESS)
    {
        fprintf(stderr, "mercury_engine: TCP init failed\n");
        HLOGE("engine", "TCP init failed: the engine is exiting");
        mercury_stop = true;
        interfaces_shutdown();
        shutdown_modem(&g_modem);
        if (!audioio_rings_external(g_audio_system))
            audioio_deinit(&g_radio_capture, &g_radio_playback);
        engine_log_shutdown();
        return -1;
    }

    /* ---- sync g_mcfg with final runtime values ---- */
    g_mcfg.ui_enabled        = ui_enabled;
    g_mcfg.ui_port           = ui_port;
    snprintf(g_mcfg.bind_address, sizeof(g_mcfg.bind_address), "%s", cfg->bind_address);
    g_mcfg.tls_enabled       = tls_enabled;
    g_mcfg.waterfall_enabled = waterfall_enabled;
    g_mcfg.ptt               = ptt_config;
    if (auto_probe)
    {
        /* Keep "auto" and unset devices in the persisted config snapshot so an
         * unrelated save (callsign, PTT, TCP ports) never locks in a one-off
         * probed or failed backend. */
        g_mcfg.input_device[0]  = '\0';
        g_mcfg.output_device[0] = '\0';
        g_mcfg.sound_system     = -1;
    }
    else
    {
        snprintf(g_mcfg.input_device,  sizeof(g_mcfg.input_device),  "%s", g_input_dev);
        snprintf(g_mcfg.output_device, sizeof(g_mcfg.output_device), "%s", g_output_dev);
        g_mcfg.sound_system = g_audio_system;
    }
    g_mcfg.capture_channel   = rx_input_channel;
    g_mcfg.arq_tcp_base_port = base_tcp_port;
    g_mcfg.broadcast_tcp_port = broadcast_port;
    g_mcfg.verbose           = verbose;
    g_mcfg.freedv_verbosity  = freedv_verbosity;

    /* ---- UI / WebSocket ---- */
    if (ui_enabled)
    {
        /* No port here: the transport says where the UI goes (a websocket's
         * URL, or the host program in the daemon build). */
        HLOGI("engine", "Initialising the UI (tls=%d, waterfall=%d)",
              tls_enabled, waterfall_enabled);
        if (ui_comm_init(&g_ui_ctx, ui_port, tls_enabled,
                         waterfall_enabled ? 1 : 0,
                         g_audio_system, g_input_dev, g_output_dev, rx_input_channel,
                         &g_mcfg, config_path) != 0)
        {
            HLOGW("engine", "UI communication init failed — running headless");
        }
    }
    else
    {
        memset(&g_ui_ctx, 0, sizeof(g_ui_ctx));
        HLOGI("engine", "UI communication disabled");
    }

    g_initialized = true;
    if (cfg->beacon_grid[0] && !gw_beacon_grid_valid(cfg->beacon_grid))
        HLOGW("engine", "[beacon] grid '%s' is not a Maidenhead locator: "
                        "beacons go without one", cfg->beacon_grid);
    if (!beacon_services_ok)
        HLOGW("engine", "[beacon] services '%s' has a name Mercury doesn't know "
                        "(hermes, uucp, nncp, chat, rms, p2p, bbs, other, dtn): beacons say no "
                        "service", cfg->beacon_services);
    if (cfg->beacon_enabled)
    {
        int iv; char grid[5]; uint32_t hz; uint64_t svc;
        gw_beacon_get_config(&iv, grid, &hz, &svc);
        char svc_names[48];
        gw_beacon_services_format(svc, svc_names, sizeof(svc_names));
        char freq[40];
        if (hz) snprintf(freq, sizeof(freq), "%u Hz", (unsigned)hz);
        else    snprintf(freq, sizeof(freq), "read from the radio");
        HLOGI("engine", "Gateway beacon on: every %d s +/- 10 %% while listening, "
                        "grid %s, frequency %s, services %s%s", iv, grid[0] ? grid : "none",
              freq, svc_names[0] ? svc_names : "not said",
              strchr(svc_names, ',') ? " (one a beacon, in turn)" : "");
    }
    HLOGI("engine", "Mercury engine initialised");
    return 0;
}

/* On the bench stations a stop now and then ran past main()'s 10 s
 * watchdog, always after the audio threads had exited and before the
 * websocket reported shutting down, and never reproduced off the station.
 * The step is recorded so the watchdog can name it. */
static const char *volatile g_shutdown_step;

const char *mercury_engine_shutdown_step(void) { return g_shutdown_step; }

/* How long an exit waits for its session's DISCONNECT to start: the callee
 * keys it in its next slot or out of turn within ARQ_CAR_ABORT_WAIT_MS
 * (10.3 s); the caller once the callee's slots are clear, which after a
 * round can be 16 s (tests/integration, ExitSaysGoodbyeCaller: "DISCONNECT
 * waits 15897 ms for the peer's slots").  A DATAC16 DISCONNECT is then
 * 3.7 s on the air, and one on the air at the limit is let finish, up to
 * ENGINE_GOODBYE_CAP_MS in all (a floor DISCONNECT is 13.5 s).  Against
 * that, the peer of an exit that says nothing holds the session until its
 * 240 s lost-peer watchdog. */
#define ENGINE_GOODBYE_MS     25000
#define ENGINE_GOODBYE_CAP_MS 40000

/* Not CALLING or ACCEPTING: no session to end yet.  A peer that answers our
 * CALL just as we exit is left with a connect nobody keeps, until its own
 * watchdog -- rare, and nothing on the air could prevent it once we are gone. */
void mercury_engine_say_goodbye(void)
{
    if (!g_initialized || mercury_stop || arq_goodbye_progress() == 0)
        return;
    arq_cmd_msg_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.type = ARQ_CMD_ABORT;
    if (arq_submit_tcp_cmd(&cmd) != 0)
        return;
    HLOGI("engine", "Exiting with a session up: ending it on the air first (one DISCONNECT, up to %d s)",
          ENGINE_GOODBYE_MS / 1000);
    uint64_t t0 = time_now_ms();
    bool keyed = false;                 /* our DISCONNECT seen on the air */
    for (;;)
    {
        if (mercury_stop) return;                   /* a forced exit: no more waiting */
        int p = arq_goodbye_progress();
        bool on_air = arq_get_trx() == 1;
        uint64_t waited = time_now_ms() - t0;
        if (p == 2 && on_air)
            keyed = true;
        /* Ended (the callee, or the caller answered), or our DISCONNECT is
         * off the air: the caller need not wait out the peer's answer. */
        if (p == 0 || (p == 2 && keyed && !on_air))
        {
            HLOGI("engine", "Session ended on the air in %llu ms%s", (unsigned long long)waited,
                  p ? " (our DISCONNECT is out; its answer not awaited)" : "");
            return;
        }
        if (waited >= ENGINE_GOODBYE_CAP_MS || (waited >= ENGINE_GOODBYE_MS && !on_air))
        {
            HLOGW("engine", "The session's DISCONNECT did not get out in %llu ms: exiting anyway",
                  (unsigned long long)waited);
            return;
        }
        hermes_usleep(50000);
    }
}

void mercury_engine_shutdown(void)
{
    if (!g_initialized) return;

    mercury_engine_say_goodbye();
    HLOGI("engine", "Shutting down");

    mercury_stop = true;
    test_shutdown_stall();

    g_shutdown_step = "tcp interfaces";
    interfaces_shutdown();
    g_shutdown_step = "modem";
    shutdown_modem(&g_modem);

    g_shutdown_step = "audio";
    if (!audioio_rings_external(g_audio_system))
        audioio_deinit(&g_radio_capture, &g_radio_playback);

    g_shutdown_step = "ui";
    ui_comm_shutdown(&g_ui_ctx);
    g_shutdown_step = "radio io";
    radio_io_shutdown();

    g_shutdown_step = "message store";
    msg_store_shutdown();
    g_shutdown_step = "done";

    HLOGI("engine", "Mercury engine shut down");
    engine_log_shutdown();

#ifdef _WIN32
    WSACleanup();
#endif

    g_initialized = false;
}

bool mercury_engine_is_initialized(void)
{
    return g_initialized;
}
