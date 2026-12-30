/* tests/sim/sim_endpoint.h
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Rhizomatica */
#ifndef SIM_ENDPOINT_H
#define SIM_ENDPOINT_H
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "arq_fsm.h"

typedef struct sim_endpoint sim_endpoint_t;

typedef struct {
    uint8_t buf[1280];
    size_t  len;
    int     packet_type;
    int     mode;
    int     burst_remaining;
    bool    present;
} sim_outframe_t;

sim_endpoint_t            *sim_endpoint_create(const char *my_call, const char *peer_call);
void                       sim_endpoint_destroy(sim_endpoint_t *ep);
arq_session_t             *sim_endpoint_session(sim_endpoint_t *ep);
const char                *sim_endpoint_call(sim_endpoint_t *ep);
void                       sim_endpoint_queue_tx(sim_endpoint_t *ep,
                                                  const uint8_t *data, size_t len);
size_t                     sim_endpoint_delivered(sim_endpoint_t *ep,
                                                   uint8_t *out, size_t out_cap);

const arq_fsm_callbacks_t *sim_endpoint_callbacks(void);
void                       sim_endpoint_set_active(sim_endpoint_t *ep);
/* This station transmits only MFSK (arq:mfsk_tx_only, set while it is active). */
void                       sim_endpoint_set_mfsk_tx(sim_endpoint_t *ep, bool on);
/* This station's own arq:short_connect and arq:fsk_ladder, set while it is
 * active.  Without this call both stations have the process's settings. */
void                       sim_endpoint_set_connect_options(sim_endpoint_t *ep, bool short_connect, bool fsk_ladder);
/* Whether it hears a frame on this mode at all: the short connect frames only
 * with arq:short_connect on (arq_handle_incoming_connect_frame). */
bool                       sim_endpoint_hears_mode(const sim_endpoint_t *ep, int mode);
sim_endpoint_t            *sim_endpoint_active(void);
bool                       sim_endpoint_take_outframe(sim_endpoint_t *ep, sim_outframe_t *out);
/* The carousel's keydown, if one was emitted since the last take; and the
 * CRC seed its decoders accept (0: plain frames only). */
bool                       sim_endpoint_take_keydown(sim_endpoint_t *ep, arq_keydown_t *out);
uint16_t                   sim_endpoint_crc_seed(sim_endpoint_t *ep);
/* The longest the application went without a delivered byte, from `since`
 * (an application's liveness timer, e.g. NNCP's ping-based one, sees this). */
void                       sim_endpoint_gap_start(sim_endpoint_t *ep, uint64_t since);
uint64_t                   sim_endpoint_max_gap(sim_endpoint_t *ep, uint64_t now);
#endif
