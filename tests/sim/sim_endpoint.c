/* tests/sim/sim_endpoint.c
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Rhizomatica */
#include "sim_endpoint.h"
#include "sim_clock.h"
#include "arq.h"    /* arq_conn, CALLSIGN_MAX_SIZE, arq_reported_bandwidth_hz */
#include "sim_channel.h"   /* SIM_MODE_PATTERN */
#include "arq_protocol.h"  /* arq_tx_mfsk_only */
#include "modem_mfsk.h"    /* mercury_mode_is_mfsk_sc */
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <assert.h>

#define SIM_TX_CAP   (256 * 1024)
#define SIM_RX_CAP   (256 * 1024)

struct sim_endpoint {
    arq_session_t sess;
    char my_call[CALLSIGN_MAX_SIZE];
    char peer_call[CALLSIGN_MAX_SIZE];

    uint8_t tx[SIM_TX_CAP]; size_t tx_head, tx_len;   /* app bytes to send   */
    uint8_t rx[SIM_RX_CAP]; size_t rx_len;            /* delivered app bytes */

    /* Frames emitted by send_tx_frame, drained by the core.  One per keydown,
     * or a burst of them in one keydown (burst_remaining > 0 on all but the
     * last: a DISCONNECT that is never retried goes twice). */
    sim_outframe_t outbox[4];
    int            outbox_n;

    /* The carousel data plane's keydown (one at a time: it keys again only
     * after TX_COMPLETE), and the seed its decoders accept. */
    arq_keydown_t  kd;
    bool           kd_present;
    uint16_t       crc_seed;

    uint64_t       last_rx_ms, max_gap_ms;   /* application liveness */
    bool           mfsk_tx;                  /* transmits only MFSK */
    bool           own_options, short_connect, fsk_ladder;   /* sim_endpoint_set_connect_options */
};

/* v1 context: set before each arq_fsm_dispatch. Also updates arq_conn.my_call_sign
 * so send_call_accept() fills the correct SRC callsign in CALL/ACCEPT frames. */
static sim_endpoint_t *s_active;

void sim_endpoint_set_active(sim_endpoint_t *ep)
{
    s_active = ep;
    if (ep) {
        snprintf(arq_conn.my_call_sign, sizeof(arq_conn.my_call_sign),
                 "%s", ep->my_call);
        arq_conn.bw = arq_reported_bandwidth_hz();
        atomic_store(&arq_tx_mfsk_only, ep->mfsk_tx ? 1 : 0);
        if (ep->own_options) {
            arq_protocol_set_short_connect(ep->short_connect);
            arq_protocol_set_fsk_ladder(ep->fsk_ladder);
        }
    }
}

void sim_endpoint_set_mfsk_tx(sim_endpoint_t *ep, bool on) { ep->mfsk_tx = on; }

void sim_endpoint_set_connect_options(sim_endpoint_t *ep, bool short_connect, bool fsk_ladder)
{
    ep->own_options = true;
    ep->short_connect = short_connect;
    ep->fsk_ladder = fsk_ladder;
}
bool sim_endpoint_hears_mode(const sim_endpoint_t *ep, int mode)
{
    return !ep->own_options || ep->short_connect || !mercury_mode_is_mfsk_sc(mode);
}

sim_endpoint_t *sim_endpoint_active(void)                    { return s_active; }
arq_session_t  *sim_endpoint_session(sim_endpoint_t *ep)     { return &ep->sess; }
const char     *sim_endpoint_call(sim_endpoint_t *ep)        { return ep->my_call; }

sim_endpoint_t *sim_endpoint_create(const char *my_call, const char *peer_call)
{
    sim_endpoint_t *ep = calloc(1, sizeof(*ep));
    if (!ep) return NULL;
    snprintf(ep->my_call,   sizeof(ep->my_call),   "%s", my_call);
    snprintf(ep->peer_call, sizeof(ep->peer_call), "%s", peer_call);
    arq_fsm_init(&ep->sess);
    return ep;
}

void sim_endpoint_destroy(sim_endpoint_t *ep)
{
    if (!ep) return;
    arq_fsm_release(&ep->sess);
    free(ep);
}

void sim_endpoint_queue_tx(sim_endpoint_t *ep, const uint8_t *data, size_t len)
{
    assert(ep->tx_len + len <= SIM_TX_CAP);
    memcpy(ep->tx + ep->tx_len, data, len);
    ep->tx_len += len;
}

size_t sim_endpoint_delivered(sim_endpoint_t *ep, uint8_t *out, size_t out_cap)
{
    size_t n = ep->rx_len < out_cap ? ep->rx_len : out_cap;
    if (out && n > 0)
        memcpy(out, ep->rx, n);
    return n;
}

bool sim_endpoint_take_outframe(sim_endpoint_t *ep, sim_outframe_t *out)
{
    if (ep->outbox_n == 0) return false;
    *out = ep->outbox[0];
    for (int i = 1; i < ep->outbox_n; i++)
        ep->outbox[i - 1] = ep->outbox[i];
    ep->outbox_n--;
    return true;
}

bool sim_endpoint_take_keydown(sim_endpoint_t *ep, arq_keydown_t *out)
{
    if (!ep->kd_present) return false;
    *out = ep->kd;
    ep->kd_present = false;
    return true;
}

uint16_t sim_endpoint_crc_seed(sim_endpoint_t *ep) { return ep->crc_seed; }

void sim_endpoint_gap_start(sim_endpoint_t *ep, uint64_t since) { ep->last_rx_ms = since; ep->max_gap_ms = 0; }

uint64_t sim_endpoint_max_gap(sim_endpoint_t *ep, uint64_t now)
{
    uint64_t tail = ep->last_rx_ms && now > ep->last_rx_ms ? now - ep->last_rx_ms : 0;
    return tail > ep->max_gap_ms ? tail : ep->max_gap_ms;
}

static void cb_send_keydown(const arq_keydown_t *kd)
{
    sim_endpoint_t *ep = s_active;
    assert(!ep->kd_present && "a carousel keydown before the last one went out");
    ep->kd = *kd;
    ep->kd_present = true;
}

/* A pattern: a keydown of one burst on SIM_MODE_PATTERN, its kind (ACK 0,
 * BREAK 1) in its one byte, so the core keys, collides and delivers it as
 * it does a keydown (sim_core.c turns it into RX_PATTERN). */
static void cb_send_pattern(int pattern_kind)
{
    sim_endpoint_t *ep = s_active;
    assert(!ep->kd_present && "a pattern before the last keydown went out");
    memset(&ep->kd, 0, sizeof(ep->kd));
    ep->kd.n = 1;
    ep->kd.f[0].mode = SIM_MODE_PATTERN;
    ep->kd.f[0].len = 1;
    ep->kd.f[0].bytes[0] = (uint8_t)pattern_kind;
    ep->kd.crc_seed = ep->crc_seed;
    ep->kd_present = true;
}

static void cb_set_crc_seed(uint16_t seed) { s_active->crc_seed = seed; }

/* ---- the shared FSM callbacks: all operate on s_active ---- */

static void cb_send_tx_frame(int packet_type, int mode, size_t frame_size,
                              const uint8_t *frame, int burst_remaining)
{
    sim_endpoint_t *ep = s_active;
    /* One plain frame per keydown (CALL/ACCEPT/DISCONNECT), or the frames of
     * one burst.  The core drains the outbox before the next dispatch that
     * can emit a frame, so a frame behind one that ended its burst means the
     * burst machinery has changed. */
    assert((ep->outbox_n == 0 || ep->outbox[ep->outbox_n - 1].burst_remaining > 0) &&
           ep->outbox_n < (int)(sizeof(ep->outbox) / sizeof(ep->outbox[0])) &&
           "send_tx_frame fired with outbox full: a second keydown before the core drained the first");
    sim_outframe_t *of = &ep->outbox[ep->outbox_n];
    assert(frame_size <= sizeof(of->buf));
    memcpy(of->buf, frame, frame_size);
    of->len             = frame_size;
    of->packet_type     = packet_type;
    of->mode            = mode;
    of->burst_remaining = burst_remaining;
    of->present         = true;
    ep->outbox_n++;
}

static void cb_notify_connected(const char *remote_call, const char *local_call, bool we_called) { (void)remote_call; (void)local_call; (void)we_called; }
static void cb_notify_pending(const char *remote_call, const char *local_call)    { (void)remote_call; (void)local_call; }
static void cb_notify_cancelpending(void)                   { }
static void cb_notify_disconnected(bool to_no_client)       { (void)to_no_client; }

static void cb_deliver_rx_data(const uint8_t *data, size_t len)
{
    sim_endpoint_t *ep = s_active;
    uint64_t now = sim_clock_now();
    if (ep->last_rx_ms && now - ep->last_rx_ms > ep->max_gap_ms)
        ep->max_gap_ms = now - ep->last_rx_ms;
    ep->last_rx_ms = now;
    if (ep->rx_len + len > SIM_RX_CAP) len = SIM_RX_CAP - ep->rx_len;
    memcpy(ep->rx + ep->rx_len, data, len);
    ep->rx_len += len;
}

static int cb_tx_backlog(void)
{
    sim_endpoint_t *ep = s_active;
    return (int)(ep->tx_len - ep->tx_head);
}

static int cb_tx_read(uint8_t *buf, size_t len)
{
    sim_endpoint_t *ep = s_active;
    size_t avail = ep->tx_len - ep->tx_head;
    if (len > avail) len = avail;
    memcpy(buf, ep->tx + ep->tx_head, len);
    ep->tx_head += len;
    return (int)len;
}

static void cb_send_buffer_status(int backlog_bytes) { (void)backlog_bytes; }

const arq_fsm_callbacks_t *sim_endpoint_callbacks(void)
{
    static const arq_fsm_callbacks_t cbs = {
        .send_tx_frame        = cb_send_tx_frame,
        .notify_connected     = cb_notify_connected,
        .notify_pending       = cb_notify_pending,
        .notify_cancelpending = cb_notify_cancelpending,
        .notify_disconnected  = cb_notify_disconnected,
        .deliver_rx_data      = cb_deliver_rx_data,
        .tx_backlog           = cb_tx_backlog,
        .tx_read              = cb_tx_read,
        .send_buffer_status   = cb_send_buffer_status,
        .send_keydown         = cb_send_keydown,
        .send_pattern         = cb_send_pattern,
        .burst_ms             = sim_channel_burst_ms,
        .set_crc_seed         = cb_set_crc_seed,
    };
    return &cbs;
}
