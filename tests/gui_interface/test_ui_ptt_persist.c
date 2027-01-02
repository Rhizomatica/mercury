/*
 * A PTT change made in the UI must survive a restart.
 *
 * Both front-ends change PTT with set_ptt_config: the web page over the
 * websocket, the Fyne app through mercury_ui_command().  The handler applies the
 * new config to the radio backend and writes it to the INI the modem was started
 * with.  Nothing tested the second half, so an edit could apply a change for the
 * running session and lose it on restart without any test noticing.
 *
 * The legacy set_radio_config command was removed (issue #219): it could only
 * express none, hermes_shm or a Hamlib model, so on a serial or CM108 station it
 * overwrote the PTT method and cleared the port, then saved that.  The last test
 * checks that an old client sending it is rejected and leaves mercury.ini as it
 * was.
 *
 * ui_communication.c is linked for real, together with the real INI code;
 * everything it would reach beyond that (radio backend, audio, modem, ARQ,
 * websocket) is a stub below.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <stdatomic.h>
#include <stdbool.h>

#include "unity.h"
#include "../../datalink_broadcast/bcast_status.h"
#include "ui_communication.h"
#include "ui_transport.h"
#include "ui_history.h"
#include "hermes_log.h"
#include "message_store.h"
#include "../radio_io/radio_io.h"
#include "../audioio/audioio.h"
#include "../modem/modem.h"
#include "../data_interfaces/net.h"
#include "../data_interfaces/tcp_interfaces.h"
#include "../common/mercury_engine.h"

/* ---- the radio backend: remembers what it was last given ---------------- */

static ptt_config_t g_radio;
static int          g_radio_restarts;
static int          g_radio_restart_rc;

void radio_io_get_config(ptt_config_t *config) { *config = g_radio; }
int  radio_io_restart(const ptt_config_t *config)
{
    g_radio = *config;
    g_radio_restarts++;
    return g_radio_restart_rc;
}
bool radio_io_get_frequency(bool allow_poll, uint64_t *frequency_hz, uint64_t *age_ms)
{ (void)allow_poll; (void)frequency_hz; (void)age_ms; return false; }
int  radio_io_get_radio_list(char ids[][16], char names[][64], int max_count)
{ (void)ids; (void)names; (void)max_count; return 0; }

/* ---- everything else the UI layer can reach: inert ---------------------- */

_Atomic bool mercury_stop = false;

void hermes_logf(hermes_log_level_t level, const char *component, const char *fmt, ...)
{ (void)level; (void)component; (void)fmt; }

void arq_conn_get_calls(char *my_call, char *src_addr, char *dst_addr, size_t bufsz)
{
    if (bufsz == 0) return;
    if (my_call)  my_call[0]  = '\0';
    if (src_addr) src_addr[0] = '\0';
    if (dst_addr) dst_addr[0] = '\0';
}
bool arq_get_runtime_snapshot(arq_runtime_snapshot_t *snapshot) { (void)snapshot; return false; }

static int  g_audio_restarts;
static bool g_cap_unresolved;
static bool g_play_unresolved;
static int  g_mock_dev_count;
static char g_mock_dev_ids[4][AUDIO_DEV_STR_MAX];
static char g_mock_dev_names[4][AUDIO_DEV_STR_MAX];

int  audioio_available_subsystems(int *subsystems, int max) { (void)subsystems; (void)max; return 0; }
bool audioio_health_ok(char *reason, size_t reasonlen)
{ if (reason && reasonlen) reason[0] = '\0'; return true; }
void audioio_health_reason(char *buf, size_t buflen) { if (buf && buflen) buf[0] = '\0'; }
bool audioio_device_unresolved(int mode) { return mode ? g_cap_unresolved : g_play_unresolved; }
int  audioio_restart(const char *capture_dev, const char *playback_dev,
                     int audio_subsys, int capture_channel_layout)
{ (void)capture_dev; (void)playback_dev; (void)audio_subsys; (void)capture_channel_layout; g_audio_restarts++; return 0; }
int  audioio_wait_healthy(int timeout_ms) { (void)timeout_ms; return 0; }
void audioio_hl2_set(const audioio_hl2_settings *s) { (void)s; }
void audioio_hl2_get(audioio_hl2_settings *s) { memset(s, 0, sizeof(*s)); }
/* Two enumerated devices, as Windows names a radio's USB codec. */
int  audioio_device_name(int audio_subsys, int mode, const char *id, char *name, size_t len)
{
    (void)audio_subsys;
    const char *n = NULL;
    if (mode == 1 && strcmp(id, "{0.0.1.00000000}.{cap-1}") == 0)  n = "Microphone (3- USB Audio CODEC )";
    if (mode == 0 && strcmp(id, "{0.0.0.00000000}.{play-1}") == 0) n = "Speakers (3- USB Audio CODEC )";
    snprintf(name, len, "%s", n ? n : "");
    return n ? 0 : -1;
}
int  get_soundcard_list(int audio_system, int mode,
                        char ids[][AUDIO_DEV_STR_MAX], char dev_names[][AUDIO_DEV_STR_MAX], int max_count)
{
    (void)audio_system; (void)mode;
    int n = g_mock_dev_count < max_count ? g_mock_dev_count : max_count;
    for (int i = 0; i < n; i++) {
        snprintf(ids[i], AUDIO_DEV_STR_MAX, "%s", g_mock_dev_ids[i]);
        snprintf(dev_names[i], AUDIO_DEV_STR_MAX, "%s", g_mock_dev_names[i]);
    }
    return n;
}

int   modem_get_rx_spectrum_seq(float *out_dB, int max_bins, uint64_t *seq_out)
{ (void)out_dB; (void)max_bins; (void)seq_out; return 0; }
float modem_get_tx_gain(void) { return 1.0f; }
float modem_get_tx_peak_dbfs(void) { return -100.0f; }
/* The broadcast plane in the status (listen mode, busy, carousel). */
bool arq_session_active(void) { return false; }
int   mercury_cli_mode_count(void) { return 0; }
char *freedv_mode_names[] = { "" };
int   freedv_modes[] = { 0 };
int   modem_get_listen_mode(void) { return -1; }
void bcast_carousel_get(bcast_car_status_t *out) { memset(out, 0, sizeof(*out)); }
const char *bcast_car_state_name(bcast_car_state_t st) { (void)st; return "idle"; }
bool  modem_get_rx_freq_offset(float *hz, uint64_t *age_ms) { (void)hz; (void)age_ms; return false; }
void  modem_set_spectrum_enabled(bool enabled) { (void)enabled; }
void  modem_set_tx_gain(float linear) { (void)linear; }

char *msg_store_snapshot(size_t *count_out, size_t *len_out)
{ if (count_out) *count_out = 0; if (len_out) *len_out = 0; return NULL; }
int      net_get_status(int port_type) { (void)port_type; return 0; }
uint32_t tnc_get_last_bitrate_bps(void) { return 0; }
float    tnc_get_last_snr(void) { return 0.0f; }

int  ui_device_list_to_json(const char *type_name, const ui_device_t *devs, int count,
                            const char *selected, char *buf, size_t buflen)
{ (void)type_name; (void)devs; (void)count; (void)selected; (void)buf; (void)buflen; return 0; }
void ui_devices_disambiguate(ui_device_t *devs, int count) { (void)devs; (void)count; }
char *ui_history_frame_build(const char *snap, size_t count, size_t snap_len)
{ (void)snap; (void)count; (void)snap_len; return NULL; }
int  ui_status_to_json(const ui_status_t *st, char *buf, size_t buflen)
{ (void)st; (void)buf; (void)buflen; return 0; }

int  ui_transport_broadcast_binary(const void *data, size_t len)
{ (void)data; (void)len; return 0; }
int  ui_transport_broadcast_json(const char *json) { (void)json; return 0; }
int  ui_transport_init(uint16_t port, const char *bind_addr, bool tls_enabled, const char *tls_cert_path,
                       const char *tls_key_path, ui_transport_command_fn on_command,
                       ui_transport_connect_fn on_connect, void *user)
{ (void)port; (void)bind_addr; (void)tls_enabled; (void)tls_cert_path; (void)tls_key_path;
  (void)on_command; (void)on_connect; (void)user; return 0; }
void ui_transport_shutdown(void) {}

/* ---- fixture ------------------------------------------------------------- */

static char    g_ini[256];
static ui_ctx_t g_ctx;

/* A station on Hamlib, as saved in its INI -- the state an operator starts from. */
void setUp(void)
{
    snprintf(g_ini, sizeof(g_ini), "/tmp/mercury_ui_ptt_persist_%d.ini", (int)getpid());
    remove(g_ini);

    memset(&g_ctx, 0, sizeof(g_ctx));
    pthread_mutex_init(&g_ctx.cfg_mutex, NULL);
    cfg_set_defaults(&g_ctx.cfg);
    g_ctx.cfg.ptt.method       = PTT_METHOD_HAMLIB;
    g_ctx.cfg.ptt.hamlib_model = 1049;
    snprintf(g_ctx.cfg.ptt.device, sizeof(g_ctx.cfg.ptt.device), "/dev/ttyUSB1");
    snprintf(g_ctx.cfg_path, sizeof(g_ctx.cfg_path), "%s", g_ini);
    TEST_ASSERT_TRUE(cfg_write(&g_ctx.cfg, g_ini));
    g_radio_restart_rc = 0;

    g_radio          = g_ctx.cfg.ptt;
    g_radio_restarts = 0;
    g_audio_restarts = 0;
    g_cap_unresolved = false;
    g_play_unresolved = false;
    g_mock_dev_count = 0;
}

void tearDown(void)
{
    pthread_mutex_destroy(&g_ctx.cfg_mutex);
    remove(g_ini);
}

static int send_cmd(const char *name, const char *v1, const char *v2, const char *v3,
                    const char *v4, const char *v5, const char *v6, const char *v7)
{
    ws_command_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    snprintf(cmd.command, sizeof(cmd.command), "%s", name);
    snprintf(cmd.value,  sizeof(cmd.value),  "%s", v1 ? v1 : "");
    snprintf(cmd.value2, sizeof(cmd.value2), "%s", v2 ? v2 : "");
    snprintf(cmd.value3, sizeof(cmd.value3), "%s", v3 ? v3 : "");
    snprintf(cmd.value4, sizeof(cmd.value4), "%s", v4 ? v4 : "");
    snprintf(cmd.value5, sizeof(cmd.value5), "%s", v5 ? v5 : "");
    snprintf(cmd.value6, sizeof(cmd.value6), "%s", v6 ? v6 : "");
    snprintf(cmd.value7, sizeof(cmd.value7), "%s", v7 ? v7 : "");
    return ui_comm_handle_command(&g_ctx, &cmd);
}

/* What the modem would load on its next start. */
static mercury_config reload(void)
{
    mercury_config r;
    cfg_set_defaults(&r);
    TEST_ASSERT_TRUE_MESSAGE(cfg_read(&r, g_ini), "saved INI does not parse");
    return r;
}

/* ---- tests --------------------------------------------------------------- */

/* The case #219 broke: switching to a serial interface (an AIOC / DigiRig
 * keying both lines, RTS inverted).  It must be applied AND be what the next
 * start reads back -- method, port and every serial option. */
void test_set_ptt_config_serial_is_saved(void)
{
    TEST_ASSERT_EQUAL_INT(0, send_cmd("set_ptt_config", "serial", "/dev/ttyACM0",
                                      "", "", "both", "rts", ""));

    TEST_ASSERT_EQUAL_INT_MESSAGE(1, g_radio_restarts, "change was not applied to the radio");
    TEST_ASSERT_EQUAL_INT(PTT_METHOD_SERIAL, g_radio.method);

    mercury_config r = reload();
    TEST_ASSERT_EQUAL_INT_MESSAGE(PTT_METHOD_SERIAL, r.ptt.method,
        "PTT method was applied but not saved: it is lost on restart");
    TEST_ASSERT_EQUAL_STRING("/dev/ttyACM0", r.ptt.device);
    TEST_ASSERT_EQUAL_INT(PTT_LINE_BOTH, r.ptt.serial_line);
    TEST_ASSERT_TRUE(r.ptt.serial_invert_rts);
    TEST_ASSERT_FALSE(r.ptt.serial_invert_dtr);
}

/* The sbitx stations: hermes_shm, the INI form of -S. */
void test_set_ptt_config_hermes_shm_is_saved(void)
{
    TEST_ASSERT_EQUAL_INT(0, send_cmd("set_ptt_config", "hermes_shm", "",
                                      "", "", "", "", ""));
    mercury_config r = reload();
    TEST_ASSERT_EQUAL_INT(PTT_METHOD_HERMES_SHM, r.ptt.method);
}

/* A CM108 interface, chosen by its GPIO pin. */
void test_set_ptt_config_cm108_is_saved(void)
{
    TEST_ASSERT_EQUAL_INT(0, send_cmd("set_ptt_config", "cm108", "",
                                      "", "", "", "", "4"));
    mercury_config r = reload();
    TEST_ASSERT_EQUAL_INT(PTT_METHOD_CM108, r.ptt.method);
    TEST_ASSERT_EQUAL_INT(4, r.ptt.cm108_gpio);
}

/* GPIO PTT (Raspberry Pi): the chip comes in value2, active-low in value6,
 * the BCM line in value7.  The serial/Hamlib device stays as it was saved,
 * so going back to it later needs no retyping. */
void test_set_ptt_config_gpio_is_saved_and_keeps_the_device(void)
{
    TEST_ASSERT_EQUAL_INT(0, send_cmd("set_ptt_config", "gpio", "/dev/gpiochip4",
                                      "", "", "", "true", "27"));
    TEST_ASSERT_EQUAL_INT(1, g_radio_restarts);
    mercury_config r = reload();
    TEST_ASSERT_EQUAL_INT(PTT_METHOD_GPIO, r.ptt.method);
    TEST_ASSERT_EQUAL_STRING("/dev/gpiochip4", r.ptt.gpio_chip);
    TEST_ASSERT_EQUAL_UINT(27, r.ptt.gpio_line);
    TEST_ASSERT_TRUE(r.ptt.gpio_invert);
    TEST_ASSERT_EQUAL_STRING_MESSAGE("/dev/ttyUSB1", r.ptt.device,
        "choosing GPIO overwrote the saved serial/Hamlib device");
}

/* A GPIO line that is not a non-negative number is refused, ini untouched. */
void test_set_ptt_config_gpio_bad_line_is_refused(void)
{
    const char *bad[] = { "-1", "abc", "17x" };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        TEST_ASSERT_NOT_EQUAL_MESSAGE(0, send_cmd("set_ptt_config", "gpio", "/dev/gpiochip0",
                                                  "", "", "", "", bad[i]), bad[i]);
    }
    TEST_ASSERT_EQUAL_INT(0, g_radio_restarts);
    mercury_config r = reload();
    TEST_ASSERT_EQUAL_INT(PTT_METHOD_HAMLIB, r.ptt.method);
}

/* A change the handler refuses must leave the saved config alone. */
void test_rejected_set_ptt_config_does_not_touch_the_ini(void)
{
    TEST_ASSERT_NOT_EQUAL(0, send_cmd("set_ptt_config", "carrier_pigeon", "",
                                      "", "", "", "", ""));
    TEST_ASSERT_EQUAL_INT(0, g_radio_restarts);
    mercury_config r = reload();
    TEST_ASSERT_EQUAL_INT(PTT_METHOD_HAMLIB, r.ptt.method);
    TEST_ASSERT_EQUAL_STRING("/dev/ttyUSB1", r.ptt.device);
}

/* Issue #219: an old client still sending set_radio_config (mercury-qt, a
 * stale cached web page) must be refused -- it used to switch a serial or CM108
 * station to Hamlib or "none", clear its port, and save that. */
void test_legacy_set_radio_config_is_refused(void)
{
    TEST_ASSERT_EQUAL_INT(0, send_cmd("set_ptt_config", "serial", "/dev/ttyACM0",
                                      "", "", "both", "rts", ""));
    g_radio_restarts = 0;

    TEST_ASSERT_NOT_EQUAL_MESSAGE(0, send_cmd("set_radio_config", "-1", "",
                                              "", "", "", "", ""),
        "the removed legacy command was accepted");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, g_radio_restarts,
        "the legacy command restarted the radio");

    mercury_config r = reload();
    TEST_ASSERT_EQUAL_INT(PTT_METHOD_SERIAL, r.ptt.method);
    TEST_ASSERT_EQUAL_STRING("/dev/ttyACM0", r.ptt.device);
}

/* arq_protocol.c's switch, which ui_communication.c sets. */
_Atomic int arq_answer_bw500 = 1;
void arq_protocol_set_answer_bw500(bool on) { atomic_store(&arq_answer_bw500, on ? 1 : 0); }

/* Settings > Connections, "Accept 500 Hz connections": live, and saved. */
void test_set_answer_bw500_is_live_and_saved(void)
{
    TEST_ASSERT_EQUAL_INT(0, send_cmd("set_answer_bw500", "off", "", "", "", "", "", ""));
    TEST_ASSERT_EQUAL_INT(0, atomic_load(&arq_answer_bw500));
    TEST_ASSERT_FALSE_MESSAGE(reload().answer_bw500, "refused now, but not saved: back on at restart");
    TEST_ASSERT_EQUAL_INT(0, send_cmd("set_answer_bw500", "on", "", "", "", "", "", ""));
    TEST_ASSERT_EQUAL_INT(1, atomic_load(&arq_answer_bw500));
    TEST_ASSERT_TRUE(reload().answer_bw500);
}

/* Anything but on or off changes nothing. */
void test_set_answer_bw500_bad_value_is_refused(void)
{
    TEST_ASSERT_EQUAL_INT(0, send_cmd("set_answer_bw500", "off", "", "", "", "", "", ""));
    TEST_ASSERT_EQUAL_INT(-1, send_cmd("set_answer_bw500", "maybe", "", "", "", "", "", ""));
    TEST_ASSERT_EQUAL_INT(0, atomic_load(&arq_answer_bw500));
    TEST_ASSERT_FALSE(reload().answer_bw500);
}

/* The embedded chat client persists its "My callsign" with set_callsign so it
 * is remembered on the next start instead of falling back to "NOCALL". */
void test_set_callsign_is_saved(void)
{
    TEST_ASSERT_EQUAL_INT(0, send_cmd("set_callsign", "PU2UIT-3",
                                      "", "", "", "", "", ""));

    mercury_config r = reload();
    TEST_ASSERT_EQUAL_STRING_MESSAGE("PU2UIT-3", r.callsign,
        "callsign was accepted but not saved: it is lost on restart");
}

/* Clearing the callsign from the chat window must also persist. */
void test_set_callsign_clear_is_saved(void)
{
    TEST_ASSERT_EQUAL_INT(0, send_cmd("set_callsign", "PU2UIT",
                                      "", "", "", "", "", ""));
    TEST_ASSERT_EQUAL_INT(0, send_cmd("set_callsign", "",
                                      "", "", "", "", "", ""));

    mercury_config r = reload();
    TEST_ASSERT_EQUAL_STRING("", r.callsign);
}

/* A chosen sound card is saved with its name, which finds it again when
 * Windows gives it a new id (N3JXB 2026-11-11, K7EK 2026-11-10). */
void test_set_audio_config_saves_the_device_names(void)
{
    TEST_ASSERT_EQUAL_INT(0, send_cmd("set_audio_config", "{0.0.1.00000000}.{cap-1}",
                                      "{0.0.0.00000000}.{play-1}", "left", "", "", "", ""));

    mercury_config r = reload();
    TEST_ASSERT_EQUAL_STRING("{0.0.1.00000000}.{cap-1}", r.input_device);
    TEST_ASSERT_EQUAL_STRING("Microphone (3- USB Audio CODEC )", r.input_device_name);
    TEST_ASSERT_EQUAL_STRING("{0.0.0.00000000}.{play-1}", r.output_device);
    TEST_ASSERT_EQUAL_STRING("Speakers (3- USB Audio CODEC )", r.output_device_name);
}

/* A device not in the list has no name to save: none, not a stale one. */
void test_set_audio_config_unknown_device_saves_no_name(void)
{
    TEST_ASSERT_EQUAL_INT(0, send_cmd("set_audio_config", "{0.0.1.00000000}.{cap-1}",
                                      "{0.0.0.00000000}.{play-1}", "left", "", "", "", ""));
    TEST_ASSERT_EQUAL_INT(0, send_cmd("set_audio_config", "hw:9,0", "hw:9,0",
                                      "left", "", "", "", ""));

    mercury_config r = reload();
    TEST_ASSERT_EQUAL_STRING("hw:9,0", r.input_device);
    TEST_ASSERT_EQUAL_STRING("", r.input_device_name);
    TEST_ASSERT_EQUAL_STRING("", r.output_device_name);
}

/* Issue #722: the TNC ports are set from the GUI, so two modems can share a
 * PC.  They are saved for the next start. */
void test_set_tcp_ports_is_saved(void)
{
    TEST_ASSERT_EQUAL_INT(0, send_cmd("set_tcp_ports", "8400", "8200",
                                      "", "", "", "", ""));
    mercury_config r = reload();
    TEST_ASSERT_EQUAL_INT(8400, r.arq_tcp_base_port);
    TEST_ASSERT_EQUAL_INT(8200, r.broadcast_tcp_port);
}

/* A later, unrelated save keeps the new ports: the handler changed the
 * config every save writes from. */
void test_set_tcp_ports_survives_a_later_save(void)
{
    TEST_ASSERT_EQUAL_INT(0, send_cmd("set_tcp_ports", "8400", "8200",
                                      "", "", "", "", ""));
    TEST_ASSERT_EQUAL_INT(0, send_cmd("set_callsign", "PU2UIT",
                                      "", "", "", "", "", ""));
    mercury_config r = reload();
    TEST_ASSERT_EQUAL_INT(8400, r.arq_tcp_base_port);
    TEST_ASSERT_EQUAL_INT(8200, r.broadcast_tcp_port);
}

/* Ports that cannot work are refused and the INI keeps the old ones. */
void test_set_tcp_ports_bad_values_are_refused(void)
{
    const char *bad[][2] = {
        { "",      "8100" },   /* missing */
        { "abc",   "8100" },   /* not a number */
        { "8300x", "8100" },
        { "0",     "8100" },   /* out of range */
        { "65535", "8100" },   /* no room for the data port */
        { "8300",  "70000" },
        { "8300",  "8300" },   /* broadcast on the control port */
        { "8300",  "8301" },   /* broadcast on the data port */
        { "-8300", "8100" },   /* negative */
        { "8300",  "-1" },
        { "99999999999999999999", "8100" },   /* overflows long */
        { "4294975596", "8100" },             /* 8300 + 2^32: no wrap to 8300 */
        { "8300 ", "8100" },   /* trailing junk */
        { "83.0",  "8100" },
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        TEST_ASSERT_NOT_EQUAL_MESSAGE(0, send_cmd("set_tcp_ports", bad[i][0], bad[i][1],
                                                  "", "", "", "", ""), bad[i][0]);
    }
    mercury_config r = reload();
    TEST_ASSERT_EQUAL_INT(DEFAULT_ARQ_PORT, r.arq_tcp_base_port);
    TEST_ASSERT_EQUAL_INT(DEFAULT_BROADCAST_PORT, r.broadcast_tcp_port);
}

/* The UI's own websocket port cannot be taken by a TNC port. */
void test_set_tcp_ports_refuses_the_ui_port(void)
{
    g_ctx.ws_port = 10000;
    TEST_ASSERT_NOT_EQUAL(0, send_cmd("set_tcp_ports", "9999", "8100",
                                      "", "", "", "", ""));
    TEST_ASSERT_NOT_EQUAL(0, send_cmd("set_tcp_ports", "8300", "10000",
                                      "", "", "", "", ""));
    TEST_ASSERT_EQUAL_INT(0, send_cmd("set_tcp_ports", "10001", "8100",
                                      "", "", "", "", ""));
}

/* The check itself, at its edges. */
void test_tcp_ports_problem_edges(void)
{
    TEST_ASSERT_NULL(ui_comm_tcp_ports_problem(1, 3, 0));
    TEST_ASSERT_NULL(ui_comm_tcp_ports_problem(65534, 1, 0));    /* data on 65535 */
    TEST_ASSERT_NULL(ui_comm_tcp_ports_problem(8300, 65535, 0));
    TEST_ASSERT_NULL(ui_comm_tcp_ports_problem(8300, 8302, 0));
    TEST_ASSERT_NULL(ui_comm_tcp_ports_problem(8300, 8299, 0));
    TEST_ASSERT_NULL_MESSAGE(ui_comm_tcp_ports_problem(8300, 8100, 0),
        "ui_port 0 means no UI port and must clash with nothing");

    TEST_ASSERT_NOT_NULL(ui_comm_tcp_ports_problem(0, 8100, 0));
    TEST_ASSERT_NOT_NULL(ui_comm_tcp_ports_problem(65535, 8100, 0));
    TEST_ASSERT_NOT_NULL(ui_comm_tcp_ports_problem(8300, 0, 0));
    TEST_ASSERT_NOT_NULL(ui_comm_tcp_ports_problem(8300, 65536, 0));
    TEST_ASSERT_NOT_NULL(ui_comm_tcp_ports_problem(8300, 8300, 0));
    TEST_ASSERT_NOT_NULL(ui_comm_tcp_ports_problem(8300, 8301, 0));
    TEST_ASSERT_NOT_NULL(ui_comm_tcp_ports_problem(10000, 8100, 10000));  /* control */
    TEST_ASSERT_NOT_NULL(ui_comm_tcp_ports_problem(9999, 8100, 10000));   /* data */
    TEST_ASSERT_NOT_NULL(ui_comm_tcp_ports_problem(8300, 10000, 10000));  /* broadcast */
}

/* A mercury.ini that cannot be written (a read-only install folder on
 * Windows) must not be reported as saved, and the refused ports must not
 * ride along with the next setting that does save. */
void test_set_tcp_ports_unwritable_ini_is_an_error(void)
{
    snprintf(g_ctx.cfg_path, sizeof(g_ctx.cfg_path),
             "/nonexistent-mercury-dir/mercury.ini");
    TEST_ASSERT_NOT_EQUAL_MESSAGE(0, send_cmd("set_tcp_ports", "8400", "8200",
                                              "", "", "", "", ""),
        "ports that could not be written were reported as saved");
    TEST_ASSERT_EQUAL_INT(DEFAULT_ARQ_PORT, g_ctx.cfg.arq_tcp_base_port);
    TEST_ASSERT_EQUAL_INT(DEFAULT_BROADCAST_PORT, g_ctx.cfg.broadcast_tcp_port);

    snprintf(g_ctx.cfg_path, sizeof(g_ctx.cfg_path), "%s", g_ini);
    TEST_ASSERT_EQUAL_INT(0, send_cmd("set_callsign", "PU2UIT",
                                      "", "", "", "", "", ""));
    mercury_config r = reload();
    TEST_ASSERT_EQUAL_INT(DEFAULT_ARQ_PORT, r.arq_tcp_base_port);
    TEST_ASSERT_EQUAL_INT(DEFAULT_BROADCAST_PORT, r.broadcast_tcp_port);
}

/* A full disk: the open succeeds and the writes fail.  Still not "saved". */
void test_set_tcp_ports_full_disk_is_an_error(void)
{
    if (access("/dev/full", W_OK) != 0)
        TEST_IGNORE_MESSAGE("no /dev/full on this system");
    snprintf(g_ctx.cfg_path, sizeof(g_ctx.cfg_path), "/dev/full");
    TEST_ASSERT_NOT_EQUAL_MESSAGE(0, send_cmd("set_tcp_ports", "8400", "8200",
                                              "", "", "", "", ""),
        "a write that failed on a full disk was reported as saved");
    TEST_ASSERT_EQUAL_INT(DEFAULT_ARQ_PORT, g_ctx.cfg.arq_tcp_base_port);
    TEST_ASSERT_EQUAL_INT(DEFAULT_BROADCAST_PORT, g_ctx.cfg.broadcast_tcp_port);
}

/* With no mercury.ini path there is nowhere to save: an error, not "saved". */
void test_set_tcp_ports_without_ini_path_is_an_error(void)
{
    g_ctx.cfg_path[0] = '\0';
    TEST_ASSERT_NOT_EQUAL(0, send_cmd("set_tcp_ports", "8400", "8200",
                                      "", "", "", "", ""));
    TEST_ASSERT_EQUAL_INT(DEFAULT_ARQ_PORT, g_ctx.cfg.arq_tcp_base_port);
}

/* Without a running UI context both getters give the defaults. */
void test_tcp_port_getters_without_ui_give_the_defaults(void)
{
    int a = -1, b = -1;
    ui_comm_get_tcp_ports(&a, &b);
    TEST_ASSERT_EQUAL_INT(DEFAULT_ARQ_PORT, a);
    TEST_ASSERT_EQUAL_INT(DEFAULT_BROADCAST_PORT, b);
    a = b = -1;
    ui_comm_get_saved_tcp_ports(&a, &b);
    TEST_ASSERT_EQUAL_INT(DEFAULT_ARQ_PORT, a);
    TEST_ASSERT_EQUAL_INT(DEFAULT_BROADCAST_PORT, b);
    /* NULL outputs are allowed. */
    ui_comm_get_tcp_ports(NULL, NULL);
    ui_comm_get_saved_tcp_ports(NULL, NULL);
}

/* Through the running engine's UI, as the Fyne app reaches it
 * (ui_comm_command): after set_tcp_ports the saved ports change but the
 * reported live ports stay where the listeners are until a restart -- the
 * Mercury Client must not be pointed at ports nothing listens on yet. */
void test_set_tcp_ports_keeps_reporting_the_live_ports(void)
{
    static ui_ctx_t live;   /* the publisher thread keeps a pointer to it */
    mercury_config start;
    cfg_set_defaults(&start);
    start.arq_tcp_base_port  = 8300;
    start.broadcast_tcp_port = 8100;

    TEST_ASSERT_EQUAL_INT(0, ui_comm_init(&live, 10000, false, 0, 0, "", "", 0,
                                          &start, g_ini));

    int a, b;
    ui_comm_get_tcp_ports(&a, &b);
    TEST_ASSERT_EQUAL_INT(8300, a);
    TEST_ASSERT_EQUAL_INT(8100, b);

    TEST_ASSERT_EQUAL_INT(0, ui_comm_command("set_tcp_ports", "8400", "8200",
                                             "", "", "", "", ""));

    ui_comm_get_tcp_ports(&a, &b);
    TEST_ASSERT_EQUAL_INT_MESSAGE(8300, a, "live ARQ port moved before a restart");
    TEST_ASSERT_EQUAL_INT_MESSAGE(8100, b, "live broadcast port moved before a restart");
    ui_comm_get_saved_tcp_ports(&a, &b);
    TEST_ASSERT_EQUAL_INT(8400, a);
    TEST_ASSERT_EQUAL_INT(8200, b);

    mercury_config r = reload();
    TEST_ASSERT_EQUAL_INT(8400, r.arq_tcp_base_port);
    TEST_ASSERT_EQUAL_INT(8200, r.broadcast_tcp_port);

    /* The UI port the engine was started with is refused here too. */
    TEST_ASSERT_NOT_EQUAL(0, ui_comm_command("set_tcp_ports", "8300", "10000",
                                             "", "", "", "", ""));

    mercury_stop = true;
    ui_comm_shutdown(&live);
}

static void test_get_audio_devices_keeps_disconnected_with_saved_name(void)
{
    /* Simulate a saved Windows WASAPI GUID whose USB codec is currently off
     * (get_soundcard_list stub returns 0 live devices). */
    ui_ctx_t live;
    mercury_config cfg = g_ctx.cfg;
    snprintf(cfg.input_device, sizeof(cfg.input_device), "{0.0.1.00000000}.{cap-1}");
    snprintf(cfg.input_device_name, sizeof(cfg.input_device_name),
             "Microphone (3- USB Audio CODEC )");
    snprintf(cfg.output_device, sizeof(cfg.output_device), "{0.0.0.00000000}.{play-no-name}");
    cfg.output_device_name[0] = '\0';

    mercury_stop = false;
    TEST_ASSERT_EQUAL_INT(0, ui_comm_init(&live, 10000, false,
                                          1, 0, cfg.input_device, cfg.output_device,
                                          0, &cfg, g_ini));

    ui_device_t devs[8];
    char selected[256] = "";
    int n = ui_comm_get_audio_devices(UI_DEV_CAPTURE, devs, 8, selected, sizeof(selected));
    TEST_ASSERT_EQUAL_INT(1, n);
    TEST_ASSERT_EQUAL_STRING("{0.0.1.00000000}.{cap-1}", selected);
    TEST_ASSERT_EQUAL_STRING("{0.0.1.00000000}.{cap-1}", devs[0].id);
    TEST_ASSERT_EQUAL_STRING("Microphone (3- USB Audio CODEC ) (not connected)", devs[0].name);

    /* Without a saved friendly name, fall back to the raw device id. */
    n = ui_comm_get_audio_devices(UI_DEV_PLAYBACK, devs, 8, selected, sizeof(selected));
    TEST_ASSERT_EQUAL_INT(1, n);
    TEST_ASSERT_EQUAL_STRING("{0.0.0.00000000}.{play-no-name}", devs[0].id);
    TEST_ASSERT_EQUAL_STRING("{0.0.0.00000000}.{play-no-name} (not connected)", devs[0].name);

    mercury_stop = true;
    ui_comm_shutdown(&live);
}

static void test_get_audio_devices_skips_placeholder_for_non_enumerating_subsystems(void)
{
    const int non_enum[] = {
        AUDIO_SUBSYSTEM_SHM,
        AUDIO_SUBSYSTEM_NULL,
        AUDIO_SUBSYSTEM_FIFO,
        AUDIO_SUBSYSTEM_SOCK,
        AUDIO_SUBSYSTEM_RTP,
    };
    for (size_t i = 0; i < sizeof(non_enum) / sizeof(non_enum[0]); i++) {
        ui_ctx_t live;
        mercury_config cfg = g_ctx.cfg;
        snprintf(cfg.input_device, sizeof(cfg.input_device), "239.255.72.1,lo");
        snprintf(cfg.output_device, sizeof(cfg.output_device), "239.255.72.2");

        mercury_stop = false;
        TEST_ASSERT_EQUAL_INT(0, ui_comm_init(&live, 10000, false,
                                              1, non_enum[i], cfg.input_device, cfg.output_device,
                                              0, &cfg, g_ini));
        ui_device_t devs[8];
        char selected[256] = "";
        int n = ui_comm_get_audio_devices(UI_DEV_CAPTURE, devs, 8, selected, sizeof(selected));
        TEST_ASSERT_EQUAL_INT(0, n);
        TEST_ASSERT_EQUAL_STRING("239.255.72.1,lo", selected);

        mercury_stop = true;
        ui_comm_shutdown(&live);
    }

    /* HL2 enumerates discovered boards, so a fixed address keeps its placeholder. */
    ui_ctx_t live;
    mercury_config cfg = g_ctx.cfg;
    snprintf(cfg.input_device, sizeof(cfg.input_device), "192.168.1.50");
    cfg.input_device_name[0] = '\0';
    mercury_stop = false;
    TEST_ASSERT_EQUAL_INT(0, ui_comm_init(&live, 10000, false,
                                          1, AUDIO_SUBSYSTEM_HL2, cfg.input_device, cfg.output_device,
                                          0, &cfg, g_ini));
    ui_device_t devs[8];
    char selected[256] = "";
    int n = ui_comm_get_audio_devices(UI_DEV_CAPTURE, devs, 8, selected, sizeof(selected));
    TEST_ASSERT_EQUAL_INT(1, n);
    TEST_ASSERT_EQUAL_STRING("192.168.1.50 (not connected)", devs[0].name);

    mercury_stop = true;
    ui_comm_shutdown(&live);
}

static void test_get_audio_devices_unresolved_reused_index_shows_placeholder_and_refuses_apply(void)
{
    /* Another card ("HDA Intel HDMI") now occupies plughw:2,0 while the saved
     * radio ("USB Audio CODEC") is missing or ambiguous. */
    g_mock_dev_count = 1;
    snprintf(g_mock_dev_ids[0], AUDIO_DEV_STR_MAX, "plughw:2,0");
    snprintf(g_mock_dev_names[0], AUDIO_DEV_STR_MAX, "HDA Intel HDMI");
    g_cap_unresolved = true;

    ui_ctx_t live;
    mercury_config cfg = g_ctx.cfg;
    snprintf(cfg.input_device, sizeof(cfg.input_device), "plughw:2,0");
    snprintf(cfg.input_device_name, sizeof(cfg.input_device_name), "USB Audio CODEC");
    snprintf(cfg.output_device, sizeof(cfg.output_device), "plughw:2,0");
    snprintf(cfg.output_device_name, sizeof(cfg.output_device_name), "HDA Intel HDMI");

    mercury_stop = false;
    TEST_ASSERT_EQUAL_INT(0, ui_comm_init(&live, 10000, false,
                                          1, AUDIO_SUBSYSTEM_ALSA,
                                          cfg.input_device, cfg.output_device,
                                          0, &cfg, g_ini));

    ui_device_t devs[8];
    char selected[256] = "";
    int n = ui_comm_get_audio_devices(UI_DEV_CAPTURE, devs, 8, selected, sizeof(selected));
    TEST_ASSERT_EQUAL_INT(2, n);
    TEST_ASSERT_EQUAL_STRING("plughw:2,0", devs[0].id);
    TEST_ASSERT_EQUAL_STRING("HDA Intel HDMI", devs[0].name);
    TEST_ASSERT_EQUAL_STRING("__unresolved__:plughw:2,0", devs[1].id);
    TEST_ASSERT_EQUAL_STRING("USB Audio CODEC (not connected)", devs[1].name);
    TEST_ASSERT_EQUAL_STRING("__unresolved__:plughw:2,0", selected);

    /* Pressing Apply without changing the unresolved device must be refused
     * and must NOT call audioio_restart() on the wrong card or default. */
    TEST_ASSERT_NOT_EQUAL(0, ui_comm_command("set_audio_config", "__unresolved__:plughw:2,0",
                                             "plughw:2,0", "left", "", "", "", ""));
    TEST_ASSERT_EQUAL_INT(0, g_audio_restarts);

    /* Empty capture (channel-only Apply) while capture is unresolved must also be refused. */
    TEST_ASSERT_NOT_EQUAL(0, ui_comm_command("set_audio_config", "", "plughw:2,0",
                                             "right", "", "", "", ""));
    TEST_ASSERT_EQUAL_INT(0, g_audio_restarts);

    /* Switching subsystem (e.g. alsa -> pulse) even when a client sends the
     * previous subsystem's __unresolved__: placeholder must succeed and drop
     * the synthetic placeholder ID so the new subsystem picks its default. */
    TEST_ASSERT_EQUAL_INT(0, ui_comm_command("set_audio_config", "__unresolved__:plughw:2,0", "plughw:2,0",
                                             "left", "pulse", "", "", ""));
    TEST_ASSERT_EQUAL_INT(1, g_audio_restarts);
    TEST_ASSERT_EQUAL_STRING("", live.selected_capture_dev);

    /* Explicitly selecting a real connected device is allowed and restarts audio. */
    TEST_ASSERT_EQUAL_INT(0, ui_comm_command("set_audio_config", "plughw:2,0", "plughw:2,0",
                                             "left", "alsa", "", "", ""));
    TEST_ASSERT_EQUAL_INT(2, g_audio_restarts);

    mercury_stop = true;
    ui_comm_shutdown(&live);
}

static void test_set_ptt_config_hamlib_saved_even_when_radio_off(void)
{
    g_radio_restart_rc = -1;
    TEST_ASSERT_NOT_EQUAL(0, send_cmd("set_ptt_config", "hamlib", "/dev/ttyUSB0",
                                      "3073", "115200", "", "", ""));

    mercury_config r = reload();
    TEST_ASSERT_EQUAL_INT(PTT_METHOD_HAMLIB, r.ptt.method);
    TEST_ASSERT_EQUAL_INT(3073, r.ptt.hamlib_model);
    TEST_ASSERT_EQUAL_STRING("/dev/ttyUSB0", r.ptt.device);
    TEST_ASSERT_EQUAL_INT(115200, r.ptt.hamlib_serial_speed);
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_set_ptt_config_serial_is_saved);
    RUN_TEST(test_set_ptt_config_hermes_shm_is_saved);
    RUN_TEST(test_set_ptt_config_cm108_is_saved);
    RUN_TEST(test_set_ptt_config_gpio_is_saved_and_keeps_the_device);
    RUN_TEST(test_set_ptt_config_gpio_bad_line_is_refused);
    RUN_TEST(test_rejected_set_ptt_config_does_not_touch_the_ini);
    RUN_TEST(test_set_ptt_config_hamlib_saved_even_when_radio_off);
    RUN_TEST(test_legacy_set_radio_config_is_refused);
    RUN_TEST(test_set_answer_bw500_is_live_and_saved);
    RUN_TEST(test_set_answer_bw500_bad_value_is_refused);
    RUN_TEST(test_set_callsign_is_saved);
    RUN_TEST(test_set_callsign_clear_is_saved);
    RUN_TEST(test_set_audio_config_saves_the_device_names);
    RUN_TEST(test_set_audio_config_unknown_device_saves_no_name);
    RUN_TEST(test_set_tcp_ports_is_saved);
    RUN_TEST(test_set_tcp_ports_survives_a_later_save);
    RUN_TEST(test_set_tcp_ports_bad_values_are_refused);
    RUN_TEST(test_set_tcp_ports_refuses_the_ui_port);
    RUN_TEST(test_tcp_ports_problem_edges);
    RUN_TEST(test_set_tcp_ports_unwritable_ini_is_an_error);
    RUN_TEST(test_set_tcp_ports_full_disk_is_an_error);
    RUN_TEST(test_set_tcp_ports_without_ini_path_is_an_error);
    RUN_TEST(test_tcp_port_getters_without_ui_give_the_defaults);
    /* Last: these start the UI's publisher thread. */
    RUN_TEST(test_set_tcp_ports_keeps_reporting_the_live_ports);
    RUN_TEST(test_get_audio_devices_keeps_disconnected_with_saved_name);
    RUN_TEST(test_get_audio_devices_skips_placeholder_for_non_enumerating_subsystems);
    RUN_TEST(test_get_audio_devices_unresolved_reused_index_shows_placeholder_and_refuses_apply);
    return UNITY_END();
}
