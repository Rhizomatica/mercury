/* tests/sim/test_car_sensed_slot.c -- car_sensed_slot_key_by: the callee's
 * ABORT DISCONNECT, keyed out of turn after a keydown of the caller's it
 * sensed but did not decode, ends inside the answer slot every keydown of
 * the caller's opens.  Checked against the caller's own slot arithmetic
 * (m_note, m_log_add, mslot_hi), not a copy of it: the shortest slot the
 * caller notes, on every ladder, with the floor's patterns on or off and the
 * caller control-deaf or not.  Includes carousel.c for its statics.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "unity.h"
#include "../../datalink_arq/carousel.c"

static void io_keydown(void *ctx, const car_frame_t *frames, int n) { (void)ctx; (void)frames; (void)n; }
static void io_bind_rx(void *ctx, int mode) { (void)ctx; (void)mode; }
static void io_pattern(void *ctx, int kind) { (void)ctx; (void)kind; }

void setUp(void) {}
void tearDown(void) {}

static void make(car_t *c, const int *ladder, bool master, bool pattern)
{
    car_io_t io;
    memset(&io, 0, sizeof(io));
    io.keydown = io_keydown;
    io.bind_rx = io_bind_rx;
    if (pattern) io.pattern = io_pattern;
    car_init(c, &io, 0, 0);
    c->ladder = ladder;
    c->master = master;
}

static const struct { const int *ladder; const char *bw; } LADDERS[] = {
    { LADDER, "BW2300" }, { LADDER_500, "BW500" }, { LADDER_2750, "BW2750" },
};
#define NLADDERS (sizeof LADDERS / sizeof LADDERS[0])

/* The caller's first slot after a keydown that ended at e, as it notes the
 * shortest it ever opens: a control answer (s_ctl_for, either deaf bit),
 * decoded within a pattern's allowance, opening a teardown keydown's guard
 * past e (car_log_ctl / car_log_disconnect) or TG_MS (m_key_plan). */
static uint64_t shortest_slot_end(const int *ladder, bool pattern, uint64_t e)
{
    uint64_t hi = UINT64_MAX;
    for (int deaf = 0; deaf < 2; deaf++)
        for (int teardown = 0; teardown < 2; teardown++) {
            car_t m;
            make(&m, ladder, true, pattern);
            m_note(&m, KD_REQ, s_ctl_for(&m, deaf), D_PAT_MS, 0, 0);
            m_log_add(&m, e);
            if (teardown) m.mlog[m.nmlog - 1].tg = GUARD_MS;
            uint64_t h = mslot_hi(&m, &m.mlog[m.nmlog - 1], 0);
            if (h < hi) hi = h;
        }
    return hi;
}

/* One control-mode DISCONNECT fits, keyed from the reply guard past the
 * caller's end for at least a deferral step; it ends inside the caller's
 * shortest slot. */
void test_one_disconnect_fits_the_shortest_slot(void)
{
    const uint64_t e = 100000;
    const uint32_t air = (uint32_t)mode_air(ARQ_CONTROL_MODE);
    for (size_t li = 0; li < NLADDERS; li++)
        for (int pattern = 0; pattern < 2; pattern++) {
            car_t s;
            make(&s, LADDERS[li].ladder, false, pattern);
            uint64_t by = car_sensed_slot_key_by(&s, e, air);
            char msg[128];
            snprintf(msg, sizeof msg, "%s patterns %d: key by %llu", LADDERS[li].bw, pattern,
                     (unsigned long long)by);
            TEST_ASSERT_TRUE_MESSAGE(by >= e + ARQ_CHANNEL_GUARD_MS + ARQ_CHANNEL_DEFER_MS, msg);
            uint64_t end = by + LEAD_MAX_MS + air + TAIL_MS;
            snprintf(msg, sizeof msg, "%s patterns %d: ends %llu, slot %llu", LADDERS[li].bw, pattern,
                     (unsigned long long)end, (unsigned long long)shortest_slot_end(LADDERS[li].ladder, pattern, e));
            TEST_ASSERT_TRUE_MESSAGE(end <= shortest_slot_end(LADDERS[li].ladder, pattern, e), msg);
        }
}

/* Two copies (a marginal peer, a lost link) do not fit: the blind bound
 * decides for them, as before. */
void test_two_copies_do_not_fit(void)
{
    const uint32_t air = (uint32_t)mode_air(ARQ_CONTROL_MODE);
    for (size_t li = 0; li < NLADDERS; li++) {
        car_t s;
        make(&s, LADDERS[li].ladder, false, true);
        TEST_ASSERT_EQUAL_UINT64(0, car_sensed_slot_key_by(&s, 100000, 2 * air));
    }
}

/* The caller has no such slot to key in; nor is there one before a keydown
 * of the peer's was sensed. */
void test_caller_and_unsensed_get_none(void)
{
    car_t c;
    make(&c, LADDER, true, true);
    TEST_ASSERT_EQUAL_UINT64(0, car_sensed_slot_key_by(&c, 100000, (uint32_t)mode_air(ARQ_CONTROL_MODE)));
    make(&c, LADDER, false, true);
    TEST_ASSERT_EQUAL_UINT64(0, car_sensed_slot_key_by(&c, 0, (uint32_t)mode_air(ARQ_CONTROL_MODE)));
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_one_disconnect_fits_the_shortest_slot);
    RUN_TEST(test_two_copies_do_not_fit);
    RUN_TEST(test_caller_and_unsensed_get_none);
    return UNITY_END();
}
