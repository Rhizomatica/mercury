/* HERMES Modem - PTT-oriented radio I/O abstraction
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
 */

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <stdatomic.h>

#ifdef HAVE_HAMLIB
#include "net_probe.h"              /* before rig.h: winsock2.h first */
#include <hamlib/rig.h>
#include "rigctl_parse.h"
#endif

#include "radio_io.h"
#include "radio_port.h"
#include "serial_ptt.h"
#include "cm108_ptt.h"
#include "gpio_ptt.h"
#include "../common/hermes_log.h"

#define RADIO_LOG_TAG "radio-io"
#define FREQUENCY_POLL_INTERVAL_MS 5000U
#define FREQUENCY_POST_PTT_QUIET_MS 2000U
#define FREQUENCY_SLOW_READ_MS 100U

#ifdef HAVE_HERMES_SHM
#include "sbitx_io.h"
#include "radio_cmds.h"
#include "shm_utils.h"
#include <stddef.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#endif

typedef struct {
    int  (*open)(const ptt_config_t *config);
    int  (*set)(bool on);
    void (*close)(void);
} ptt_backend_t;

/* One process owns one PTT endpoint.  The mutex serializes UI restarts against
 * modem keying and also protects the selected config/backend pointer. */
static pthread_mutex_t g_radio_mutex = PTHREAD_MUTEX_INITIALIZER;
static ptt_config_t g_config = {
    .method = PTT_METHOD_NONE,
    .device = {0},
    .hamlib_model = RADIO_TYPE_NONE,
    .hamlib_serial_speed = 0,
    .hamlib_log_level = 0
};
static const ptt_backend_t *g_backend = NULL;
static bool g_ptt_active = false;
static uint64_t g_last_ptt_off_ms = 0;
static uint64_t g_frequency_attempt_ms = 0;
static atomic_uint_fast64_t g_frequency_hz = 0;
static atomic_uint_fast64_t g_frequency_read_ms = 0;
static atomic_bool g_frequency_valid = false;

static const char *ptt_method_name(ptt_method_t method)
{
    switch (method)
    {
    case PTT_METHOD_NONE:        return "none";
    case PTT_METHOD_HAMLIB:      return "hamlib";
    case PTT_METHOD_SERIAL:      return "serial";
    case PTT_METHOD_CM108:       return "cm108";
    case PTT_METHOD_GPIO:        return "gpio";
    case PTT_METHOD_HERMES_SHM:  return "hermes_shm";
    default:                     return "unknown";
    }
}

/* ------------------------------------------------------------------------- */
/* Hamlib backend                                                            */

/* radio_io_set_usb_fd(): one "usb:..." device and the descriptor for it. */
static char g_usb_device[256];
static int g_usb_fd = -1;
static pthread_mutex_t g_usb_lock = PTHREAD_MUTEX_INITIALIZER;

void radio_io_set_usb_fd(const char *device, int fd)
{
    pthread_mutex_lock(&g_usb_lock);
    snprintf(g_usb_device, sizeof(g_usb_device), "%s", fd >= 0 && device ? device : "");
    g_usb_fd = fd >= 0 && device ? fd : -1;
    pthread_mutex_unlock(&g_usb_lock);
}

#ifdef HAVE_HAMLIB
static RIG *g_radio = NULL;

/* Hamlib's error text can end in a line break (on Windows, the system's
 * "Access denied\r\n"), which split our log line in two.  Copy it without
 * the trailing whitespace. */
static const char *rig_err_text(const char *text, char *buf, size_t len)
{
    snprintf(buf, len, "%s", text ? text : "");
    size_t n = strlen(buf);
    while (n > 0 && (buf[n - 1] == '\r' || buf[n - 1] == '\n' ||
                     buf[n - 1] == ' ' || buf[n - 1] == '\t'))
        buf[--n] = '\0';
    return buf;
}

static radio_port_kind_t radio_io_port_kind(rig_model_t model)
{
    switch ((rig_port_t)rig_get_caps_int(model, RIG_CAPS_PORT_TYPE))
    {
    case RIG_PORT_SERIAL:
        return RADIO_PORT_KIND_SERIAL;
    case RIG_PORT_NETWORK:
    case RIG_PORT_UDP_NETWORK:
        return RADIO_PORT_KIND_NETWORK;
    default:
        return RADIO_PORT_KIND_OTHER;
    }
}

static const char *radio_io_model_name(rig_model_t model)
{
    const char *name = rig_get_caps_cptr(model, RIG_CAPS_MODEL_NAME_CPTR);
    return name ? name : "this rig";
}

/* Configuration tokens are held as long: Hamlib 4.5 calls the type token_t,
 * 4.6 on hamlib_token_t with token_t kept only as a compatibility alias, and
 * both are typedefs of long. */
static void radio_io_set_conf_cb(const char *key, const char *value, void *ctx)
{
    RIG *radio = (RIG *)ctx;
    long tok = rig_token_lookup(radio, key);
    if (tok == RIG_CONF_END)
    {
        HLOGW(RADIO_LOG_TAG, "hamlib_conf: '%s' is not a Hamlib setting for this rig", key);
        return;
    }
    int rc = rig_set_conf(radio, tok, value);
    if (rc != RIG_OK)
        HLOGW(RADIO_LOG_TAG, "hamlib_conf: %s=%s refused: %d", key, value, rc);
    else
        HLOGI(RADIO_LOG_TAG, "hamlib_conf: %s=%s", key, value);
}

/* The current value of a Hamlib setting, or "" if it cannot be read.
 * rig_get_conf2 (Hamlib 4.5 on) is told the buffer size; rig_get_conf, which
 * assumed 128 bytes, is deprecated from 4.7. */
static const char *radio_io_get_conf(RIG *radio, const char *key, char *buf, int len)
{
    buf[0] = '\0';
    long tok = rig_token_lookup(radio, key);
    if (tok == RIG_CONF_END || rig_get_conf2(radio, tok, buf, len) != RIG_OK)
        buf[0] = '\0';
    return buf;
}

/* Returns which of RTS (1) and DTR (2) it held low by default. */

static bool radio_io_usb_fd_for(const char *device, char *out, size_t len)
{
    bool hit;
    pthread_mutex_lock(&g_usb_lock);
    hit = g_usb_fd >= 0 && !strcmp(device, g_usb_device);
    if (hit)
        snprintf(out, len, "usbfd:%d", g_usb_fd);
    pthread_mutex_unlock(&g_usb_lock);
    return hit;
}

static int radio_io_apply_hamlib_conf(RIG *radio, rig_model_t model,
                                      const char *device_path,
                                      int serial_speed,
                                      const char *hamlib_conf)
{
    int rc, defaulted = 0;
    bool serial = radio_io_port_kind(model) == RADIO_PORT_KIND_SERIAL;

    char usbfd[32];
    if (device_path && radio_io_usb_fd_for(device_path, usbfd, sizeof(usbfd)))
    {
        HLOGI(RADIO_LOG_TAG, "%s: the USB device the UI opened, %s", device_path, usbfd);
        device_path = usbfd;
    }

    if (device_path && device_path[0])
    {
        rc = rig_set_conf(radio, rig_token_lookup(radio, "rig_pathname"),
                          device_path);
        if (rc != RIG_OK)
            HLOGW(RADIO_LOG_TAG, "rig_set_conf(rig_pathname) failed: %d", rc);
    }

    if (serial_speed > 0 && !serial)
        HLOGI(RADIO_LOG_TAG,
              "hamlib_serial_speed=%d ignored: %s is not a serial rig",
              serial_speed, radio_io_model_name(model));
    else if (serial_speed > 0)
    {
        char rate[16];
        snprintf(rate, sizeof(rate), "%d", serial_speed);
        rc = rig_set_conf(radio, rig_token_lookup(radio, "serial_speed"), rate);
        if (rc != RIG_OK)
            HLOGW(RADIO_LOG_TAG, "rig_set_conf(serial_speed) failed: %d", rc);
        else
            HLOGI(RADIO_LOG_TAG, "Hamlib serial speed overridden to %d baud",
                  serial_speed);
    }

    if (hamlib_conf && hamlib_conf[0] &&
        radio_conf_pairs(hamlib_conf, radio_io_set_conf_cb, radio) < 0)
        HLOGW(RADIO_LOG_TAG, "hamlib_conf '%s' ignored: use key=value[,key=value...]",
              hamlib_conf);

    if (!serial)
        return 0;

    /* Hold RTS and DTR low on the CAT port (issue #294).  Linux raises both
     * when a serial port opens, and Hamlib leaves them as it finds them unless
     * told otherwise -- so an IC-7300 whose USB SEND is mapped to RTS or DTR
     * transmitted for as long as Mercury held the port, with rig_set_ptt never
     * called.  Not a line the operator set in hamlib_conf, and not one Hamlib
     * would then refuse to open with: PTT by that line on this same port, or
     * RTS under hardware handshake (rig_open's -RIG_ECONF checks). */
    char ptt[128], hs[128], pttpath[128];
    radio_io_get_conf(radio, "ptt_type", ptt, sizeof(ptt));
    radio_io_get_conf(radio, "serial_handshake", hs, sizeof(hs));
    radio_io_get_conf(radio, "ptt_pathname", pttpath, sizeof(pttpath));
    bool ptt_here = !pttpath[0] || !device_path || !strcmp(pttpath, device_path);
    static const struct { const char *key, *ptt; bool hw_conflict; } lines[] = {
        { "rts_state", "RTS", true  },
        { "dtr_state", "DTR", false },
    };
    for (size_t i = 0; i < sizeof(lines) / sizeof(lines[0]); i++)
    {
        if (radio_conf_sets(hamlib_conf, lines[i].key))
            continue;
        if (ptt_here && !strcmp(ptt, lines[i].ptt))
            continue;
        if (lines[i].hw_conflict && !strcmp(hs, "Hardware"))
            continue;
        rc = rig_set_conf(radio, rig_token_lookup(radio, lines[i].key), "OFF");
        if (rc != RIG_OK)
            HLOGW(RADIO_LOG_TAG, "rig_set_conf(%s=OFF) failed: %d", lines[i].key, rc);
        else
            defaulted |= 1 << i;
    }
    if (defaulted)
        HLOGI(RADIO_LOG_TAG, "CAT port: RTS and DTR held low unless PTT or hamlib_conf uses them");
    return defaulted;
}

static void radio_io_warn_port_mismatch(rig_model_t model,
                                        const char *device_path)
{
    radio_port_verdict_t verdict =
        radio_port_check(radio_io_port_kind(model), device_path);
    const char *advice = radio_port_advice(verdict);
    if (advice)
        HLOGW(RADIO_LOG_TAG, "PTT device '%s' looks wrong for %s -- %s",
              device_path, radio_io_model_name(model), advice);
}

static int hamlib_open(const ptt_config_t *config)
{
    if (config->hamlib_model <= 0)
    {
        HLOGE(RADIO_LOG_TAG, "Hamlib PTT requires a positive model ID");
        return -1;
    }

    rig_set_debug((enum rig_debug_level_e)config->hamlib_log_level);
    g_radio = rig_init(config->hamlib_model);
    if (!g_radio)
    {
        HLOGE(RADIO_LOG_TAG, "Unknown Hamlib rig model %d or initialization error",
              config->hamlib_model);
        HLOGE(RADIO_LOG_TAG, "Check available radios with -K");
        return -1;
    }

    int defaulted = radio_io_apply_hamlib_conf(g_radio, config->hamlib_model,
                                               config->device,
                                               config->hamlib_serial_speed,
                                               config->hamlib_conf);
    radio_io_warn_port_mismatch(config->hamlib_model, config->device);

    errno = 0;                      /* see hamlib_ptt */
    int ret = rig_open(g_radio);
    /* A port without modem-control lines -- a pty from socat or ser2net, a
     * com0com pair, some Bluetooth serial links -- refuses the ioctl, and
     * Hamlib then fails the whole open over lines it was only asked to hold
     * low.  Before holding them low, such ports opened fine: give it back. */
    if (ret != RIG_OK && defaulted)
    {
        char err[256];
        HLOGW(RADIO_LOG_TAG, "rig_open failed (%s) holding RTS/DTR low; "
              "retrying with the lines as the port leaves them",
              rig_err_text(rigerror2(ret), err, sizeof err));
        if (defaulted & 1)
            rig_set_conf(g_radio, rig_token_lookup(g_radio, "rts_state"), "Unset");
        if (defaulted & 2)
            rig_set_conf(g_radio, rig_token_lookup(g_radio, "dtr_state"), "Unset");
        errno = 0;
        ret = rig_open(g_radio);
    }
    if (ret != RIG_OK)
    {
        char err[256];
        HLOGE(RADIO_LOG_TAG, "rig_open(%s) failed: %s (%d)",
              config->device[0] ? config->device : "default",
              rig_err_text(rigerror2(ret), err, sizeof err), ret);
        const char *advice = radio_port_advice(
            radio_port_check(radio_io_port_kind(config->hamlib_model),
                             config->device));
        if (advice)
            HLOGE(RADIO_LOG_TAG, "%s", advice);
        rig_cleanup(g_radio);
        g_radio = NULL;
        return -1;
    }

    if (g_radio->caps->rig_model == RIG_MODEL_NETRIGCTL)
    {
        errno = 0;
        int rc = rig_set_vfo_opt(g_radio, netrigctl_get_vfo_mode(g_radio));
        if (rc != RIG_OK)
            HLOGW(RADIO_LOG_TAG, "Failed to set NetRigCtl VFO option: %d", rc);
    }

    HLOGI(RADIO_LOG_TAG, "PTT method: Hamlib (model %d, device %s)",
          config->hamlib_model,
          config->device[0] ? config->device : "default");
    HLOGI(RADIO_LOG_TAG, "Hamlib runtime: %s",
          hamlib_version2 ? hamlib_version2 : "version unknown");
    return 0;
}

/* A workaround for the older Hamlib the stations run (4.6.2), fixed in later
 * releases, so not a bug to report: its read_string_generic() (iofunc.c)
 * sleeps 5 ms after every reply byte while errno == EAGAIN, and never clears
 * errno, since a successful read leaves it alone.  A thread that reaches
 * Hamlib with an EAGAIN left from its own non-blocking I/O pays that per
 * byte -- ~60 ms more key-up for an Icom CI-V echo + ack (seen as 23 -> 134
 * ms get_level in hermes-radio-daemon).  So errno is cleared before every
 * Hamlib call that talks to the radio: open, keying, frequency poll, close. */
static int hamlib_ptt(bool on)
{
    errno = 0;
    return rig_set_ptt(g_radio, RIG_VFO_CURR, on ? RIG_PTT_ON : RIG_PTT_OFF);
}

/* A network rig's session does not survive its server: when rigctld (or
 * FLRig, a FlexRadio...) restarts, Hamlib's socket is dead and every later
 * call fails with -RIG_EIO ("Broken pipe"), so the station never keys again,
 * and a PTT OFF that fails leaves a rig keyed that Mercury can no longer
 * release.  Reopen the session from the same config and retry the one call.
 * A server on another host can also vanish without closing the connection
 * (power lost, Wi-Fi dropped, a NAT forgetting the flow): writes still
 * succeed, and the call fails with -RIG_ETIMEOUT instead.  That session is
 * just as dead, and even when the server only answered late, its late reply
 * would be read as the answer to the next command; so a timeout reopens it
 * too.  The cost, when the server is fine but the radio behind it does not
 * answer, is one more timeout on a call that was failing anyway.
 * Serial rigs are left alone: their open can take seconds and a USB fd handed
 * over by the UI cannot be opened twice.  Key-ups (and the idle retry below)
 * make at most one attempt every HAMLIB_REOPEN_INTERVAL_MS.  An unkey is not
 * paced: a late unkey costs a carrier left on air.
 *
 * Each attempt is bounded.  Hamlib's own connect has no timeout, and to a
 * host that answers nothing the kernel's SYN retries run for ~135 s (Linux
 * defaults) -- with the radio lock held, on the keying path.  So a TCP rig's
 * host is first asked, without blocking, whether it answers at all within
 * HAMLIB_REOPEN_PROBE_MS (net_probe.h); if it does not, rig_open() is not
 * called and the attempt costs that much.  A device string the probe cannot
 * read (none, ":port" alone) is left to Hamlib as before.  Name resolution
 * stays the system resolver's to bound.  Caller holds g_radio_mutex. */
#define HAMLIB_REOPEN_INTERVAL_MS 3000U
#define HAMLIB_REOPEN_PROBE_MS 1500
#define HAMLIB_PROBE_CLOSE_WAIT_MS 500  /* for the server to close the probe */
#define HAMLIB_PROBE_SETTLE_MS 50       /* ...and finish its teardown */
static uint64_t g_hamlib_reopen_ms = 0;

/* Is the rig's host there?  false only when a TCP rig's host was asked and
 * did not answer; anything the probe cannot judge is left to rig_open().
 * A probe that connected leaves its socket in *held, for the caller to close
 * with net_probe_close_settled() before rig_open(): closed at once, rigctld
 * (to 4.7) can still be tearing it down when rig_open() connects, and close
 * the new session's socket in passing; held open, a single-client server
 * (SDR++) would make rig_open() wait behind it (net_probe.h). */
static bool hamlib_host_answers(net_probe_sock_t *held)
{
    char host[256], port[8];

    *held = NET_PROBE_BAD_SOCK;
    if ((rig_port_t)rig_get_caps_int(g_config.hamlib_model, RIG_CAPS_PORT_TYPE) !=
        RIG_PORT_NETWORK)
        return true;                /* UDP: nothing to connect to */
    if (!radio_port_split_host(g_config.device, host, sizeof host, port, sizeof port))
        return true;

    uint64_t started = hermes_uptime_ms();
    net_probe_result_t r = net_probe_host_hold(host, port, HAMLIB_REOPEN_PROBE_MS, held);
    if (r != NET_PROBE_SILENT)
        return true;
    HLOGW(RADIO_LOG_TAG, "Hamlib reopen: %s not answering (%llu ms); not opening",
          g_config.device, (unsigned long long)(hermes_uptime_ms() - started));
    return false;
}

/* Set when a PTT OFF could not be delivered, cleared when any PTT change
 * reaches the rig.  While it is set, radio_io_service() (main loop) and the
 * UI's frequency poll retry the OFF every FREQUENCY_POLL_INTERVAL_MS, so a rig
 * keyed when its server went away is released once the server is back, not
 * at the next transmission. */
static bool g_hamlib_off_pending = false;
static uint64_t g_hamlib_off_retry_ms = 0;  /* last failed OFF or retry */

static bool hamlib_reopen(bool paced)
{
    if (radio_io_port_kind(g_config.hamlib_model) != RADIO_PORT_KIND_NETWORK)
        return false;
    uint64_t now = hermes_uptime_ms();
    if (paced && g_hamlib_reopen_ms != 0 &&
        now - g_hamlib_reopen_ms < HAMLIB_REOPEN_INTERVAL_MS)
        return false;
    g_hamlib_reopen_ms = now;

    HLOGW(RADIO_LOG_TAG, "Hamlib session to %s lost; reopening",
          g_config.device[0] ? g_config.device : "default");
    if (g_radio)
    {
        /* This session is being thrown away.  rig_close() says goodbye to
         * the server and waits for the answer, which a silent server never
         * sends: a full timeout (10 s with netrigctl) more on the keying
         * path.  Shorten it first.  Through rig_set_conf, not the port
         * struct, whose layout differs between Hamlib releases. */
        (void)rig_set_conf(g_radio, rig_token_lookup(g_radio, "timeout"), "100");
        (void)rig_set_conf(g_radio, rig_token_lookup(g_radio, "retry"), "0");
        errno = 0;                  /* see hamlib_ptt */
        rig_close(g_radio);
        rig_cleanup(g_radio);
        g_radio = NULL;
    }
    net_probe_sock_t probe;
    bool answers = hamlib_host_answers(&probe);
    (void)net_probe_close_settled(probe, HAMLIB_PROBE_CLOSE_WAIT_MS,
                                  HAMLIB_PROBE_SETTLE_MS);
    if (!answers || hamlib_open(&g_config) != 0)
    {
        HLOGW(RADIO_LOG_TAG, "Hamlib reopen failed; next attempt at the next "
              "PTT change, or within %u ms while a PTT OFF is pending",
              FREQUENCY_POLL_INTERVAL_MS);
        return false;
    }
    HLOGI(RADIO_LOG_TAG, "Hamlib session reopened");
    return true;
}

/* Send one PTT change, reopening a dead network session once.  `paced`
 * holds the reopen to HAMLIB_REOPEN_INTERVAL_MS. */
static int hamlib_send(bool on, bool paced)
{
    /* NULL here only after a failed reopen: keep trying. */
    bool reopened = !g_radio && hamlib_reopen(paced);
    int ret = -1;
    if (!g_radio)
    {
        HLOGW(RADIO_LOG_TAG, "PTT %s not sent: no Hamlib session (reopen pending)",
              on ? "ON" : "OFF");
    }
    else
    {
        ret = hamlib_ptt(on);
        if ((ret == -RIG_EIO || ret == -RIG_ETIMEOUT) && !reopened &&
            hamlib_reopen(paced))
            ret = hamlib_ptt(on);
        if (ret != RIG_OK)
        {
            char err[512];
            HLOGW(RADIO_LOG_TAG, "PTT %s failed (Hamlib model %d): %s",
                  on ? "ON" : "OFF", g_config.hamlib_model,
                  rig_err_text(rigerror(ret), err, sizeof err));
        }
    }
    if (ret == RIG_OK)
    {
        g_hamlib_off_pending = false;   /* the rig's PTT is known again */
        HLOGD(RADIO_LOG_TAG, "PTT %s via Hamlib (model %d)",
              on ? "ON" : "OFF", g_config.hamlib_model);
        return 0;
    }
    if (!on)
    {
        g_hamlib_off_pending = true;
        g_hamlib_off_retry_ms = hermes_uptime_ms();
    }
    return -1;
}

static int hamlib_set(bool on)
{
    return hamlib_send(on, on);         /* only key-ups are paced */
}

/* Retry an undelivered PTT OFF, paced like a key-up.  Never while keyed: a
 * transmission's own OFF supersedes it.  Only hamlib_send sets the flag and
 * hamlib_close clears it, so it is never set under another backend.  Caller
 * holds g_radio_mutex. */
static void hamlib_retry_pending_off(uint64_t now)
{
    if (!g_hamlib_off_pending || g_ptt_active)
        return;
    if (now - g_hamlib_off_retry_ms < FREQUENCY_POLL_INTERVAL_MS)
        return;
    g_hamlib_off_retry_ms = now;
    if (hamlib_send(false, true) == 0)
        HLOGI(RADIO_LOG_TAG, "Pending PTT OFF delivered: the rig is released");
}

static void hamlib_close(void)
{
    g_hamlib_reopen_ms = 0;         /* a new backend starts with no history */
    g_hamlib_off_pending = false;
    g_hamlib_off_retry_ms = 0;
    if (!g_radio)
        return;
    errno = 0;                      /* see hamlib_ptt */
    (void)rig_set_ptt(g_radio, RIG_VFO_CURR, RIG_PTT_OFF);
    errno = 0;                      /* ...which Hamlib's own reads may set */
    rig_close(g_radio);
    rig_cleanup(g_radio);
    g_radio = NULL;
}
#else
static int hamlib_open(const ptt_config_t *config)
{
    (void)config;
    HLOGE(RADIO_LOG_TAG,
          "Hamlib support not compiled in. Install libhamlib-dev and rebuild.");
    return -1;
}
static int hamlib_set(bool on) { (void)on; return -1; }
static void hamlib_close(void) { }
#endif

/* ------------------------------------------------------------------------- */
/* HERMES shared-memory backend                                               */

#ifdef HAVE_HERMES_SHM
static controller_conn *g_sbitx_connector = NULL;

/* The trx_v1 controller (hermes-net trx_v1-userland, uBitx) shares the same
 * key and the same controller_conn up to radio_fd, without the messaging
 * fields, so its segment is smaller; and it forwards the uBitx firmware's own
 * PTT codes, not the trx_v2 (sBitx) ones.  Told apart by the segment's size. */
#define TRX_V1_CMD_PTT_ON  0x08
#define TRX_V1_CMD_PTT_OFF 0x88
static bool   g_shm_trx_v1 = false;
static size_t g_shm_size = 0;

static size_t shm_segment_size(key_t key)
{
    struct shmid_ds ds;
    int shmid = shmget(key, 0, 0);
    if (shmid == -1 || shmctl(shmid, IPC_STAT, &ds) == -1)
        return 0;
    return (size_t)ds.shm_segsz;
}

static int shm_ptt_open(const ptt_config_t *config)
{
    (void)config;
    size_t size = shm_segment_size(SYSV_SHM_CONTROLLER_KEY_STR);
    if (size == 0)
    {
        HLOGE(RADIO_LOG_TAG,
              "Radio SHM not created. Is sbitx_controller or ubitx_controller running?");
        return -1;
    }
    if (size >= sizeof(controller_conn))
        g_shm_trx_v1 = false;
    else if (size >= offsetof(controller_conn, message))
        g_shm_trx_v1 = true;
    else
    {
        HLOGE(RADIO_LOG_TAG, "Radio SHM is %zu bytes, smaller than any "
              "controller's (%zu): not attaching", size,
              (size_t)offsetof(controller_conn, message));
        return -1;
    }
    g_shm_size = g_shm_trx_v1 ? size : sizeof(controller_conn);
    g_sbitx_connector = (controller_conn *)shm_attach(
        SYSV_SHM_CONTROLLER_KEY_STR, g_shm_size);
    if (!g_sbitx_connector)
    {
        HLOGE(RADIO_LOG_TAG, "Failed to attach to radio SHM");
        return -1;
    }
    HLOGI(RADIO_LOG_TAG, "PTT method: HERMES shared memory (%s controller)",
          g_shm_trx_v1 ? "trx_v1 uBitx" : "trx_v2 sBitx");
    return 0;
}

static int shm_ptt_set(bool on)
{
    if (!g_sbitx_connector)
        return -1;
    uint8_t command[5] = {0};
    uint8_t response[5] = {0};
    if (g_shm_trx_v1)
        command[4] = on ? TRX_V1_CMD_PTT_ON : TRX_V1_CMD_PTT_OFF;
    else
        command[4] = on ? CMD_PTT_ON : CMD_PTT_OFF;
    radio_cmd(g_sbitx_connector, command, response);
    HLOGD(RADIO_LOG_TAG, "PTT %s via HERMES SHM", on ? "ON" : "OFF");
    return 0;
}

static void shm_ptt_close(void)
{
    if (!g_sbitx_connector)
        return;
    (void)shm_ptt_set(false);
    shm_dettach(SYSV_SHM_CONTROLLER_KEY_STR,
                g_shm_size, g_sbitx_connector);
    g_sbitx_connector = NULL;
}
#else
static int shm_ptt_open(const ptt_config_t *config)
{
    (void)config;
    HLOGE(RADIO_LOG_TAG,
          "HERMES SHM PTT is only available on supported Linux builds");
    return -1;
}
static int shm_ptt_set(bool on) { (void)on; return -1; }
static void shm_ptt_close(void) { }
#endif

/* ------------------------------------------------------------------------- */
/* Serial modem-control-line backend                                         */

static const char *line_name(ptt_line_t line)
{
    switch (line)
    {
    case PTT_LINE_DTR:  return "DTR";
    case PTT_LINE_BOTH: return "RTS+DTR";
    case PTT_LINE_RTS:
    default:            return "RTS";
    }
}

static int serial_backend_open(const ptt_config_t *config)
{
    if (serial_ptt_open(config) != 0)
        return -1;
    HLOGI(RADIO_LOG_TAG, "PTT method: serial %s%s%s (device %s)",
          line_name(config->serial_line),
          (config->serial_invert_rts || config->serial_invert_dtr) ? ", inverted " : "",
          config->serial_invert_rts
              ? (config->serial_invert_dtr ? "RTS+DTR" : "RTS")
              : (config->serial_invert_dtr ? "DTR" : ""),
          config->device);
    return 0;
}

static int serial_backend_set(bool on)
{
    int rc = serial_ptt_set(on);
    if (rc == 0)
        HLOGD(RADIO_LOG_TAG, "PTT %s via serial", on ? "ON" : "OFF");
    return rc;
}

static void serial_backend_close(void)
{
    serial_ptt_close();
}

/* ------------------------------------------------------------------------- */
/* CM108 GPIO backend                                                        */

static int cm108_backend_open(const ptt_config_t *config)
{
    if (mercury_cm108_open(config) != 0)
        return -1;
    HLOGI(RADIO_LOG_TAG, "PTT method: CM108 GPIO%d", config->cm108_gpio);
    return 0;
}

static int cm108_backend_set(bool on)
{
    int rc = mercury_cm108_set(on);
    if (rc == 0)
        HLOGD(RADIO_LOG_TAG, "PTT %s via CM108 GPIO", on ? "ON" : "OFF");
    return rc;
}

static void cm108_backend_close(void)
{
    mercury_cm108_close();
}

static const ptt_backend_t HAMLIB_BACKEND = {
    hamlib_open, hamlib_set, hamlib_close
};
static const ptt_backend_t SERIAL_BACKEND = {
    serial_backend_open, serial_backend_set, serial_backend_close
};
static const ptt_backend_t CM108_BACKEND = {
    cm108_backend_open, cm108_backend_set, cm108_backend_close
};
static int gpio_backend_open(const ptt_config_t *config)
{
    if (mercury_gpio_ptt_open(config) != 0)
        return -1;

    HLOGI(RADIO_LOG_TAG, "PTT method: GPIO %s line %u%s",
          config->gpio_chip[0] ? config->gpio_chip : PTT_GPIO_CHIP_DEFAULT,
          config->gpio_line,
          config->gpio_invert ? " (active-low)" : "");
    return 0;
}

static int gpio_backend_set(bool on)
{
    return mercury_gpio_ptt_set(on);
}

static void gpio_backend_close(void)
{
    mercury_gpio_ptt_close();
}

static const ptt_backend_t GPIO_BACKEND = {
    gpio_backend_open, gpio_backend_set, gpio_backend_close
};

static const ptt_backend_t HERMES_SHM_BACKEND = {
    shm_ptt_open, shm_ptt_set, shm_ptt_close
};

static const ptt_backend_t *backend_for_method(ptt_method_t method)
{
    switch (method)
    {
    case PTT_METHOD_HAMLIB:     return &HAMLIB_BACKEND;
    case PTT_METHOD_SERIAL:     return &SERIAL_BACKEND;
    case PTT_METHOD_CM108:      return &CM108_BACKEND;
    case PTT_METHOD_GPIO:       return &GPIO_BACKEND;
    case PTT_METHOD_HERMES_SHM: return &HERMES_SHM_BACKEND;
    case PTT_METHOD_NONE:       return NULL;
    default:                    return NULL;
    }
}

static void radio_io_shutdown_locked(void)
{
    /* Never leave the radio keyed behind us.  Closing a Hamlib rig or the
     * sBitx shared memory does not unkey it, so a shutdown that lands while
     * PTT is on would leave the transmitter on after Mercury is gone. */
    if (g_backend && g_ptt_active)
    {
        (void)g_backend->set(false);
        g_ptt_active = false;
        g_last_ptt_off_ms = hermes_uptime_ms();
    }
    if (g_backend)
        g_backend->close();
    g_backend = NULL;
    g_config.method = PTT_METHOD_NONE;
    g_ptt_active = false;
    atomic_store_explicit(&g_frequency_valid, false, memory_order_release);
}

int radio_io_init(const ptt_config_t *config)
{
    if (!config)
        return -1;

    pthread_mutex_lock(&g_radio_mutex);

    if (g_backend)
        radio_io_shutdown_locked();

    g_ptt_active = false;
    g_last_ptt_off_ms = hermes_uptime_ms();
    g_frequency_attempt_ms = 0;
    atomic_store_explicit(&g_frequency_hz, 0, memory_order_relaxed);
    atomic_store_explicit(&g_frequency_read_ms, 0, memory_order_relaxed);
    atomic_store_explicit(&g_frequency_valid, false, memory_order_release);

    g_config = *config;
    g_config.device[sizeof(g_config.device) - 1] = '\0';
    if (g_config.hamlib_log_level < 0 || g_config.hamlib_log_level > 6)
    {
        HLOGW(RADIO_LOG_TAG,
              "Invalid hamlib_log_level=%d; using 0 (valid range 0..6)",
              g_config.hamlib_log_level);
        g_config.hamlib_log_level = 0;
    }
    if (g_config.hamlib_serial_speed < 0)
        g_config.hamlib_serial_speed = 0;

    HLOGI(RADIO_LOG_TAG, "Initializing PTT (method=%s, device=%s)",
          ptt_method_name(g_config.method),
          g_config.device[0] ? g_config.device : "none");

    if (g_config.method == PTT_METHOD_NONE)
    {
        HLOGI(RADIO_LOG_TAG, "Direct PTT control disabled");
        pthread_mutex_unlock(&g_radio_mutex);
        return 0;
    }

    const ptt_backend_t *backend = backend_for_method(g_config.method);
    if (!backend)
    {
        HLOGE(RADIO_LOG_TAG, "Unknown PTT method %d", (int)g_config.method);
        g_config.method = PTT_METHOD_NONE;
        pthread_mutex_unlock(&g_radio_mutex);
        return -1;
    }

    if (backend->open(&g_config) != 0)
    {
        backend->close();
        g_config.method = PTT_METHOD_NONE;
        pthread_mutex_unlock(&g_radio_mutex);
        return -1;
    }

    g_backend = backend;
    pthread_mutex_unlock(&g_radio_mutex);
    return 0;
}

void radio_io_shutdown(void)
{
    pthread_mutex_lock(&g_radio_mutex);
    HLOGI(RADIO_LOG_TAG, "Shutting down PTT method %s",
          ptt_method_name(g_config.method));
    radio_io_shutdown_locked();
    pthread_mutex_unlock(&g_radio_mutex);
}

bool radio_io_enabled(void)
{
    pthread_mutex_lock(&g_radio_mutex);
    bool enabled = (g_backend != NULL);
    pthread_mutex_unlock(&g_radio_mutex);
    return enabled;
}

static int radio_io_key(bool on)
{
    pthread_mutex_lock(&g_radio_mutex);
    if (!g_backend)
    {
        HLOGD(RADIO_LOG_TAG, "PTT %s requested while direct PTT is disabled",
              on ? "ON" : "OFF");
        pthread_mutex_unlock(&g_radio_mutex);
        return -1;
    }
    /* Track PTT at the common dispatch point so every backend participates in
     * the CAT quiet-window contract.  Mark ON before the potentially slow
     * call, but undo it if the backend fails to key. */
    if (on)
        g_ptt_active = true;

    int rc = g_backend->set(on);
    if (on && rc != 0)
        g_ptt_active = false;
    else if (!on)
    {
        g_ptt_active = false;
        g_last_ptt_off_ms = hermes_uptime_ms();
    }
    pthread_mutex_unlock(&g_radio_mutex);
    return rc;
}

int radio_io_key_on(void)  { return radio_io_key(true); }
int radio_io_key_off(void) { return radio_io_key(false); }

void radio_io_list_models(void)
{
#ifdef HAVE_HAMLIB
    list_models();
#else
    fprintf(stderr,
            "HAMLIB support not compiled in. Install libhamlib-dev and rebuild.\n");
#endif
}

int radio_io_get_radio_list(char ids[][16], char names[][64], int max_count)
{
#ifdef HAVE_HAMLIB
    return get_radio_list(ids, names, max_count);
#else
    (void)ids;
    (void)names;
    (void)max_count;
    return 0;
#endif
}

int radio_io_restart(const ptt_config_t *config)
{
    if (!config)
        return -1;
    HLOGI(RADIO_LOG_TAG, "PTT restart requested (method=%s, device=%s)",
          ptt_method_name(config->method),
          config->device[0] ? config->device : "none");

    /* radio_io_init() closes the previous backend and opens the requested one
     * while holding g_radio_mutex, so keying cannot slip between the two.
     * Some opens (notably Hamlib rig_open()) can take seconds, so callers must
     * not reconfigure PTT during a live ARQ session: modem keying deliberately
     * blocks for the entire restart to avoid touching a half-open backend. */
    return radio_io_init(config);
}

void radio_io_get_config(ptt_config_t *config)
{
    if (!config)
        return;
    pthread_mutex_lock(&g_radio_mutex);
    *config = g_config;
    pthread_mutex_unlock(&g_radio_mutex);
}

ptt_method_t radio_io_get_ptt_method(void)
{
    pthread_mutex_lock(&g_radio_mutex);
    ptt_method_t method = g_config.method;
    pthread_mutex_unlock(&g_radio_mutex);
    return method;
}

const char *radio_io_get_device_path(void)
{
    static _Thread_local char device[PTT_DEVICE_PATH_MAX];
    pthread_mutex_lock(&g_radio_mutex);
    snprintf(device, sizeof(device), "%s", g_config.device);
    pthread_mutex_unlock(&g_radio_mutex);
    return device;
}

int radio_io_get_hamlib_log_level(void)
{
    pthread_mutex_lock(&g_radio_mutex);
    int level = g_config.hamlib_log_level;
    pthread_mutex_unlock(&g_radio_mutex);
    return level;
}

static bool radio_io_copy_frequency_cache(uint64_t *frequency_hz,
                                          uint64_t *age_ms)
{
    if (!atomic_load_explicit(&g_frequency_valid, memory_order_acquire))
        return false;

    uint64_t read_ms = atomic_load_explicit(&g_frequency_read_ms,
                                             memory_order_relaxed);
    uint64_t now = hermes_uptime_ms();
    *frequency_hz = atomic_load_explicit(&g_frequency_hz,
                                         memory_order_relaxed);
    *age_ms = now >= read_ms ? now - read_ms : 0;
    return true;
}

void radio_io_report_frequency(uint64_t frequency_hz)
{
    atomic_store_explicit(&g_frequency_hz, frequency_hz, memory_order_relaxed);
    atomic_store_explicit(&g_frequency_read_ms, hermes_uptime_ms(), memory_order_relaxed);
    atomic_store_explicit(&g_frequency_valid, frequency_hz != 0, memory_order_release);
}

/* Idle housekeeping, called every few hundred ms by the main loop: retries a
 * PTT OFF that could not be delivered (hamlib_retry_pending_off).  trylock, so
 * it never waits behind keying. */
void radio_io_service(void)
{
#ifdef HAVE_HAMLIB
    if (pthread_mutex_trylock(&g_radio_mutex) != 0)
        return;
    hamlib_retry_pending_off(hermes_uptime_ms());
    pthread_mutex_unlock(&g_radio_mutex);
#endif
}

bool radio_io_get_frequency(bool allow_poll, uint64_t *frequency_hz,
                            uint64_t *age_ms)
{
    if (!frequency_hz || !age_ms)
        return false;

    /* Optional telemetry must never queue behind PTT, shutdown, or another
     * radio operation.  A skipped refresh is harmless because cache age is
     * returned with the value. */
    int lock_rc = pthread_mutex_trylock(&g_radio_mutex);
    if (lock_rc != 0)
    {
        if (lock_rc != EBUSY)
            HLOGW(RADIO_LOG_TAG, "Frequency poll lock failed: %d", lock_rc);
        return radio_io_copy_frequency_cache(frequency_hz, age_ms);
    }

#ifdef HAVE_HAMLIB
    uint64_t now = hermes_uptime_ms();
    bool poll_due = g_frequency_attempt_ms == 0 ||
                    now - g_frequency_attempt_ms >= FREQUENCY_POLL_INTERVAL_MS;
    bool post_ptt_quiet =
        now - g_last_ptt_off_ms < FREQUENCY_POST_PTT_QUIET_MS;
    /* A lost PTT OFF comes first: it releases the rig, and its reopen is
     * also what brings back the session the read below needs. */
    hamlib_retry_pending_off(now);
    if (allow_poll && poll_due && !g_ptt_active && !post_ptt_quiet &&
        g_backend == &HAMLIB_BACKEND && g_radio)
    {
        freq_t freq = 0;
        uint64_t started_ms = now;
        g_frequency_attempt_ms = now;
        errno = 0;                  /* see hamlib_ptt */
        int ret = rig_get_freq(g_radio, RIG_VFO_CURR, &freq);
        if (ret != RIG_OK)
        {
            vfo_t current_vfo = RIG_VFO_NONE;
            errno = 0;
            int vfo_ret = rig_get_vfo(g_radio, &current_vfo);
            if (vfo_ret == RIG_OK && current_vfo != RIG_VFO_NONE &&
                current_vfo != RIG_VFO_CURR)
            {
                freq = 0;
                errno = 0;
                ret = rig_get_freq(g_radio, current_vfo, &freq);
            }
        }

        now = hermes_uptime_ms();
        uint64_t elapsed_ms = now >= started_ms ? now - started_ms : 0;
        if (elapsed_ms >= FREQUENCY_SLOW_READ_MS)
            HLOGW(RADIO_LOG_TAG, "Frequency CAT read took %llu ms",
                  (unsigned long long)elapsed_ms);
        else
            HLOGD(RADIO_LOG_TAG, "Frequency CAT read took %llu ms",
                  (unsigned long long)elapsed_ms);

        if (ret == RIG_OK && freq > 0)
        {
            atomic_store_explicit(&g_frequency_hz, (uint64_t)(freq + 0.5),
                                  memory_order_relaxed);
            atomic_store_explicit(&g_frequency_read_ms, now,
                                  memory_order_relaxed);
            atomic_store_explicit(&g_frequency_valid, true,
                                  memory_order_release);
        }
        else if (ret != RIG_OK)
        {
            char err[512];
            HLOGD(RADIO_LOG_TAG, "Frequency read failed (model %d): %s",
                  g_config.hamlib_model,
                  rig_err_text(rigerror(ret), err, sizeof err));
        }
    }
#else
    (void)allow_poll;
#endif

    pthread_mutex_unlock(&g_radio_mutex);
    return radio_io_copy_frequency_cache(frequency_hz, age_ms);
}

#ifdef RADIO_IO_TEST
static int g_test_backend_result = 0;
static int g_test_backend_last_set = -1;   /* last value set(): 1 on, 0 off */

static int radio_io_test_backend_open(const ptt_config_t *config)
{
    (void)config;
    return 0;
}

static int radio_io_test_backend_set(bool on)
{
    g_test_backend_last_set = on ? 1 : 0;
    return g_test_backend_result;
}

static void radio_io_test_backend_close(void) { }

static const ptt_backend_t RADIO_IO_TEST_BACKEND = {
    radio_io_test_backend_open,
    radio_io_test_backend_set,
    radio_io_test_backend_close
};

void radio_io_test_lock(void)
{
    pthread_mutex_lock(&g_radio_mutex);
}

void radio_io_test_unlock(void)
{
    pthread_mutex_unlock(&g_radio_mutex);
}

void radio_io_test_seed_frequency(uint64_t frequency_hz, uint64_t read_ms)
{
    atomic_store_explicit(&g_frequency_hz, frequency_hz, memory_order_relaxed);
    atomic_store_explicit(&g_frequency_read_ms, read_ms, memory_order_relaxed);
    atomic_store_explicit(&g_frequency_valid, true, memory_order_release);
}

void radio_io_test_install_backend(int set_result)
{
    pthread_mutex_lock(&g_radio_mutex);
    g_backend = &RADIO_IO_TEST_BACKEND;
    g_test_backend_result = set_result;
    g_test_backend_last_set = -1;
    g_ptt_active = false;
    g_last_ptt_off_ms = UINT64_MAX;
    pthread_mutex_unlock(&g_radio_mutex);
}

bool radio_io_test_ptt_active(void)
{
    pthread_mutex_lock(&g_radio_mutex);
    bool active = g_ptt_active;
    pthread_mutex_unlock(&g_radio_mutex);
    return active;
}

int radio_io_test_backend_last_set(void)
{
    return g_test_backend_last_set;
}

uint64_t radio_io_test_last_ptt_off_ms(void)
{
    pthread_mutex_lock(&g_radio_mutex);
    uint64_t off_ms = g_last_ptt_off_ms;
    pthread_mutex_unlock(&g_radio_mutex);
    return off_ms;
}
#endif
