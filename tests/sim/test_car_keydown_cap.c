/* tests/sim/test_car_keydown_cap.c -- the keydown cap a peer reads as a
 * corruption bound is derived from each end's OWN row (keydown_cap_ms off
 * level_air), so a row that moves moves the cap with it: the fast rungs'
 * rows here moved QAM16C2W's raw cap 10 -> 11, where a 1.9.x peer drops an
 * 11-frame poll whole and the loss reads as silence, then the floor (the
 * #714 review's blocking finding).  The cap holds at the last release's
 * values (cap_held_release, carousel.c) and this test pins every rung of
 * every ladder to those values INDEPENDENTLY -- a row move that wants to
 * move a cap has to say so here first.  The same table pins
 * frame_duration_s over the probe's emitted burst: the row is the burst
 * plus scheduling slack, never under it.  Includes carousel.c for its
 * statics.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "unity.h"
#include "../../datalink_arq/carousel.c"

void setUp(void) { }
void tearDown(void) { }

/* 1.9.27's peer_keydown_cap per rung mode -- the last release's values,
 * from the release's own rows (MAX_KEYDOWN_MS / level_air, the slow rungs
 * at SLOW_RUNG_FRAMES, 15 on the control modes from the 4-bit field).
 * QAM16C2W's raw cap on the new row is 11: the hold, not the row, keeps
 * 10.  Compute along: 30000/2850 = 10, /4950 = 6, /3300 = 9, /13500 = 2,
 * /27000 = 1, /6950 = 4, /4300 = 6, /3820 = 7, /4810 = 6, /5900 = 5,
 * /4600 = 6, /2700 = 11, slow rungs 3.  Rung 7 (#747) is 1.9.28's own
 * computation -- /2370 = 12, /2050 = 14 -- no older release had the modes,
 * so their last release is their first. */
static const struct { int mode; int cap; } release_cap[] = {
    { MERCURY_MODE_MFSK,       2 },
    { MERCURY_MODE_MFSK_N32,   1 },
    { MERCURY_MODE_MFSK_W2,    4 },
    { MERCURY_MODE_PSK3,       6 },
    { FREEDV_MODE_DATAC15,     3 },
    { FREEDV_MODE_DATAC4,      3 },
    { FREEDV_MODE_DATAC3,      7 },
    { FREEDV_MODE_DATAC1,      6 },
    { FREEDV_MODE_DATAC17,     5 },
    { FREEDV_MODE_DATAC17W,    6 },
    { FREEDV_MODE_QAM16C2,     9 },
    { FREEDV_MODE_QAM16C2W,   10 },
    { FREEDV_MODE_QAM64C2,    12 },
    { FREEDV_MODE_QAM64C2W,   14 },
    { FREEDV_MODE_DATAN1,     6 },
    { FREEDV_MODE_QAM16N1,   11 },
    { FREEDV_MODE_QAM16N2,   11 },
};

static int release_cap_of(int mode)
{
    for (size_t i = 0; i < sizeof release_cap / sizeof release_cap[0]; i++)
        if (release_cap[i].mode == mode) return release_cap[i].cap;
    return -1;
}

/* Every rung of every ladder peers at the release's cap, whatever the row
 * now says: a mixed-version session reads the cap as a corruption bound
 * from each end's own table, so until peers accept a peer's cap+1, these do
 * not move.  The connect minor is not an exit (#768). */
void test_peer_cap_holds_release_values(void)
{
    static const car_t z;
    static const struct { const int *ladder; const char *bw; } ladders[] = {
        { LADDER,       "BW2300" },
        { LADDER_500,   "BW500"  },
        { LADDER_2750,  "BW2750" },
    };
    for (size_t li = 0; li < sizeof ladders / sizeof ladders[0]; li++)
        for (int lv = 0; lv < CAR_NLEVELS; lv++)
        {
            car_t c = z;
            c.ladder = ladders[li].ladder;
            int mode = lmode(&c, lv), cap = peer_keydown_cap(&c, lv);
            char msg[128];
            snprintf(msg, sizeof msg, "%s rung %d (mode %d): peer cap %d, release %d",
                     ladders[li].bw, lv, mode, cap, release_cap_of(mode));
            TEST_ASSERT_EQUAL_MESSAGE(release_cap_of(mode), cap, msg);
        }
    /* And the pin covers every rung mode there is: one ladder position per
     * entry, no mode of the table absent from the hold. */
    for (size_t i = 0; i < sizeof release_cap / sizeof release_cap[0]; i++)
    {
        char msg[96];
        snprintf(msg, sizeof msg, "mode %d: on no ladder, or held below its release cap",
                 release_cap[i].mode);
        int lv = level_of_mode(release_cap[i].mode);
        TEST_ASSERT_TRUE_MESSAGE(lv >= 0, msg);
    }
}

/* The row is the emitted burst plus scheduling slack -- never under the
 * burst, or the schedule under-estimates the audio it reserved
 * (test_car_keydown_cap's other half, the #714 review's test ask).
 * burst_train_probe's emitted bursts, one-burst trains on this tree; the
 * probe is freedv-side, so the MFSK rungs and PSK3 have no row here --
 * their rows did not move and their comments document their own on-air
 * figures (13.5/26.2/6.56 s; PSK3 3.86 s, no preamble).  Superseded as the
 * guard: test_mode_table now holds EVERY OFDM row, the two 64-QAM rows
 * (1.92 / 1.60 s) included, to the modem's own sample counts, with the
 * slack band each row keeps.  This table is the probe's record of the
 * twelve it measured, and a second witness for those. */
static const struct { int mode; float burst; } probe_burst[] = {
    { FREEDV_MODE_DATAC16,    3.30f },
    { FREEDV_MODE_DATAC15,    3.96f },
    { FREEDV_MODE_DATAC4,     5.39f },
    { FREEDV_MODE_DATAC3,     3.41f },
    { FREEDV_MODE_DATAC1,     4.40f },
    { FREEDV_MODE_DATAC17,    5.44f },
    { FREEDV_MODE_QAM16C2,    2.88f },
    { FREEDV_MODE_DATAC17W,   4.48f },
    { FREEDV_MODE_QAM16C2W,   2.40f },
    { FREEDV_MODE_DATAN1,     4.16f },
    { FREEDV_MODE_QAM16N1,    2.24f },
    { FREEDV_MODE_QAM16N2,    2.24f },
};

void test_row_covers_emitted_burst(void)
{
    for (size_t i = 0; i < sizeof probe_burst / sizeof probe_burst[0]; i++)
    {
        const arq_mode_timing_t *row = NULL;
        for (int k = 0; k < arq_mode_table_count; k++)
            if (arq_mode_table[k].freedv_mode == probe_burst[i].mode) { row = &arq_mode_table[k]; break; }
        char msg[128];
        snprintf(msg, sizeof msg, "mode %d: no timing row for the probe's burst",
                 probe_burst[i].mode);
        TEST_ASSERT_NOT_NULL_MESSAGE(row, msg);
        snprintf(msg, sizeof msg, "mode %d: row %.2f s under the emitted burst %.2f s",
                 probe_burst[i].mode, (double)row->frame_duration_s, (double)probe_burst[i].burst);
        TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(probe_burst[i].burst, row->frame_duration_s, msg);
    }
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_peer_cap_holds_release_values);
    RUN_TEST(test_row_covers_emitted_burst);
    return UNITY_END();
}
