/*
 * arq_mode_table against the modem itself (datalink_arq/arq_protocol.c)
 *
 * Every OFDM row's frame_duration_s is its burst as the modem sends it --
 * preamble, frame and postamble, from the modem's own sample counts -- plus
 * the slack the table keeps (400-460 ms on the slow rows; 200 ms on the
 * fast rungs, QAM16C2, DATAC17W and QAM16C2W, since #714's scheduling move),
 * and its payload column is the modem's.  The 64-QAM rows once carried the
 * frame alone (1.60 / 1.28 s): level_rate rated rung 7 ~1.62x rung 6 instead
 * of ~1.40x, and its round timers had 0.3 s less slack.  They keep the slow
 * band on purpose (see arq_protocol.c): at burst + 200 ms the abort
 * DISCONNECT's blind bound shortens and keys over the caller (#714 review).
 * The fast rows are held to their own narrow band, both ways.
 *
 * And every mode in the table can be a listen or beacon mode, so its frame
 * must fit the broadcast path: QAM64C2's 1192 bytes once did not
 * ("Invalid broadcast frame size: 1192").
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include <stdint.h>
#include <stdio.h>

#include "unity.h"
#include "arq_protocol.h"
#include "freedv/freedv_api.h"
#include "kiss.h"
#include "bcast_file.h"

/* virtual_clock.c's time base, which nothing here reads. */
uint64_t hermes_uptime_ms(void) { return 0; }

void setUp(void) { }
void tearDown(void) { }

void test_ofdm_rows_match_the_modem(void)
{
    int checked = 0;
    for (int i = 0; i < arq_mode_table_count; i++)
    {
        int m = arq_mode_table[i].freedv_mode;
        if (m >= 100)                      /* Mercury's own modes (MFSK, PSK) */
            continue;
        struct freedv *f = freedv_open(m);
        TEST_ASSERT_NOT_NULL_MESSAGE(f, "freedv_open failed for an arq_mode_table row");
        double fs = freedv_get_modem_sample_rate(f);
        double burst = (freedv_get_n_tx_preamble_modem_samples(f) +
                        freedv_get_n_tx_modem_samples(f) +
                        freedv_get_n_tx_postamble_modem_samples(f)) / fs;
        double margin = arq_mode_table[i].frame_duration_s - burst;
        char msg[96];
        snprintf(msg, sizeof(msg), "mode %d: table %.2f s, burst %.3f s", m,
                 arq_mode_table[i].frame_duration_s, burst);
        /* Two bands, the table's own: 200 ms of scheduling slack on the
         * fast rungs (#714), 400-460 ms on the rest.  A row that moves out
         * of its band, up or down, argues here first: a fast row moved
         * back to ~0.45 s would skew level_rate's rating of the rungs
         * against each other (rung 7 low against rung 6). */
        int fast = m == FREEDV_MODE_QAM16C2 || m == FREEDV_MODE_DATAC17W ||
                   m == FREEDV_MODE_QAM16C2W;
        double slack_lo = fast ? 0.15 : 0.35, slack_hi = fast ? 0.25 : 0.55;
        TEST_ASSERT_TRUE_MESSAGE(margin >= slack_lo && margin <= slack_hi, msg);
        TEST_ASSERT_EQUAL_MESSAGE(freedv_get_bits_per_modem_frame(f) / 8 - 2,
                                  arq_mode_table[i].payload_bytes, msg);
        freedv_close(f);
        checked++;
    }
    TEST_ASSERT_TRUE(checked >= 14);
}

void test_every_mode_fits_the_broadcast_path(void)
{
    for (int i = 0; i < arq_mode_table_count; i++)
    {
        TEST_ASSERT_TRUE(arq_mode_table[i].payload_bytes <= MAX_PAYLOAD);
        TEST_ASSERT_TRUE(arq_mode_table[i].payload_bytes <= BCAST_FILE_MAX_FRAME);
    }
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_ofdm_rows_match_the_modem);
    RUN_TEST(test_every_mode_fits_the_broadcast_path);
    return UNITY_END();
}
