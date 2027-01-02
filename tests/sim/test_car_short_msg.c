/* tests/sim/test_car_short_msg.c -- the rung a short message is asked on when
 * the link has been losing frames, and no probe near a threshold for one.  Includes carousel.c for its statics.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "unity.h"
#include "../../datalink_arq/carousel.c"

static car_t car;

void setUp(void)
{
    car_io_t io;
    memset(&io, 0, sizeof(io));
    car_init(&car, &io, 4, 4);
    car.loss_est = 0.8;
}
void tearDown(void) {}

static void score(int lv, double sent, double lost)
{
    car.rung[lv].sent = sent;
    car.rung[lv].lost = lost;
}

/* N3JXB-K7EK, 2026-11-19: DATAC1 failing, a small backlog goes in one DATAC3
 * frame. */
void test_small_message_leaves_a_failing_rung(void)
{
    score(4, 4.0, 3.0);
    TEST_ASSERT_TRUE(level_delivery(&car, 4) < SHORT_RUNG_FAILING);
    int n = 1;
    TEST_ASSERT_EQUAL_INT(3, short_rung(&car, 4, BL_SMALL_BYTES, &n));
    TEST_ASSERT_EQUAL_INT(FREEDV_MODE_DATAC3, lmode(&car, 3));
    TEST_ASSERT_EQUAL_INT(1, n);
}

/* On a rung that delivers, the loss margin still prices the lower one. */
void test_small_message_stays_on_a_rung_that_delivers(void)
{
    score(4, 10.0, 1.0);
    TEST_ASSERT_TRUE(level_delivery(&car, 4) >= SHORT_RUNG_FAILING);
    int n = 1;
    TEST_ASSERT_EQUAL_INT(4, short_rung(&car, 4, BL_SMALL_BYTES, &n));
}

/* A rung the SNR rules out is not chosen for being short. */
void test_small_message_skips_a_gated_rung(void)
{
    score(4, 4.0, 3.0);
    car.snr_valid = true;
    car.snr_ema = level_min_db(&car, 3) - SNR_GATE_DB - 1.0;
    int n = 1;
    TEST_ASSERT_NOT_EQUAL(3, short_rung(&car, 4, BL_SMALL_BYTES, &n));
}

/* Past the small bucket the margin applies, failing rung or not. */
void test_larger_message_keeps_the_loss_margin(void)
{
    score(4, 4.0, 3.0);
    int n = 1;
    TEST_ASSERT_EQUAL_INT(4, short_rung(&car, 4, 100, &n));
}

/* A short message is not asked on a rung probed within half the gate of
 * its threshold: QAM16C2 at 12 dB, DATAC17 delivering (sBitx bench,
 * 2026-11-25). */
static void short_backlog_at(float snr)
{
    car.snr_valid = true; car.snr_ema = car.snr_last = snr; car.snr_ms = 1;
    car.rung[5].rounds = 3; score(5, 10.0, 0.0);
    car.peer_short = true; car.peer_backlog = BL_SMALL;
}

void test_short_message_does_not_probe_a_marginal_rung(void)
{
    short_backlog_at(12.0f);
    TEST_ASSERT_EQUAL_INT(5, no_marginal_probe(&car, 6, s_probe_want(&car)));
    TEST_ASSERT_EQUAL_INT(5, no_marginal_probe(&car, 6, m_peer_expect(&car)));
}

/* With room to spare, or with a backlog that is not short, the probe stays. */
void test_probe_stays_with_room_or_a_long_backlog(void)
{
    short_backlog_at(14.0f);
    TEST_ASSERT_EQUAL_INT(6, no_marginal_probe(&car, 6, s_probe_want(&car)));
    short_backlog_at(12.0f);
    car.peer_backlog = BL_MEDIUM;
    TEST_ASSERT_TRUE(s_probe_want(&car) > BL_SMALL_BYTES);
    TEST_ASSERT_EQUAL_INT(6, no_marginal_probe(&car, 6, s_probe_want(&car)));
    TEST_ASSERT_EQUAL_INT(6, no_marginal_probe(&car, 6, m_peer_expect(&car)));
}

/* A large backlog said is not guessed short from a short last message
 * (review of #667): the probe stays, for S and for M. */
void test_a_large_backlog_is_not_guessed_short(void)
{
    short_backlog_at(12.0f);
    car.peer_backlog = BL_LARGE;
    car.peer_has_data = true;
    car.peer_last_msg = 40;
    TEST_ASSERT_EQUAL_INT(6, no_marginal_probe(&car, 6, s_probe_want(&car)));
    TEST_ASSERT_EQUAL_INT(6, no_marginal_probe(&car, 6, m_peer_expect(&car)));
    /* ...while with nothing said, the short last message is the guess. */
    car.peer_backlog = BL_NONE;
    TEST_ASSERT_EQUAL_INT(5, no_marginal_probe(&car, 6, s_probe_want(&car)));
    TEST_ASSERT_EQUAL_INT(5, no_marginal_probe(&car, 6, m_peer_expect(&car)));
}

/* From the floor the probe up stays, short message or not. */
void test_the_floor_still_probes_up(void)
{
    short_backlog_at(12.0f);
    score(5, 0.0, 0.0); car.rung[5].rounds = 0;
    score(0, 10.0, 0.0); car.rung[0].rounds = 3;
    TEST_ASSERT_EQUAL_INT(0, best_level(&car, NULL));
    TEST_ASSERT_EQUAL_INT(6, no_marginal_probe(&car, 6, s_probe_want(&car)));
}

/* BUFFER (#803 review): with compression on, the car reads up to 18 KB out of
 * the application's queue into comp_buf and cuts blocks from it.  Those bytes
 * are not delivered, so they count in car_tx_inflight (what the host's BUFFER
 * and the "bytes dropped" warnings add up), the open blocks' beside them. */
void test_buffer_counts_the_bytes_held_for_compression(void)
{
    car.nsb = 1;
    car.sb[0].app_len = 700;
    TEST_ASSERT_EQUAL_size_t(700, car_tx_inflight(&car));
    car.comp = true; car.comp_len = 6000; car.comp_pos = 1500;
    TEST_ASSERT_EQUAL_size_t(700 + 4500, car_tx_inflight(&car));
    TEST_ASSERT_EQUAL_size_t(700 + 4500, car_tx_inflight_unstopped(&car));
    car.sb[0].stopped = true;      /* a BREAK said the block is in: not the held bytes */
    TEST_ASSERT_EQUAL_size_t(4500, car_tx_inflight_unstopped(&car));
    car.comp = false;              /* off: whatever the fields hold is not the host's */
    TEST_ASSERT_EQUAL_size_t(700, car_tx_inflight(&car));
}

/* #803 review: with compression on, a block whose first byte is a tag other
 * than 0 (stored) or 1 (compressed) was delivered as stored, tag byte and all:
 * wrong data with no error.  It fails the session now. */
void test_an_unknown_compression_tag_fails_the_session(void)
{
    car_io_t io;
    memset(&io, 0, sizeof(io));
    car_init(&car, &io, 4, 4);
    car.comp = true;                       /* as car_set_comp(true) leaves it, without the 8 MB of models */
    car_rblock_t *r = &car.rb[car.rbase % CAR_WIN];
    memset(r, 0, sizeof *r);
    r->known = true; r->id = car.rbase; r->K = 2; r->len = 20 + BLOCK_CHECK;
    r->got[0] = r->got[1] = true;
    r->piece[0][0] = 7;                    /* neither tag */
    r->piece[0][1] = 'x';
    deliver_in_order(&car);
    TEST_ASSERT_NOT_NULL(car_failed(&car));
    TEST_ASSERT_EQUAL_INT(0, car.rx_run);  /* nothing reached the application */
    car.comp = false;
}

/* ...and a car that has failed opens no block, so nothing is keyed: a caller
 * that could not allocate its models must not send plain blocks at a peer
 * that reads them as compressed. */
static size_t some_pending(void *ctx) { (void)ctx; return 500; }
static size_t some_read(void *ctx, uint8_t *buf, size_t max)
{
    (void)ctx;
    memset(buf, 'a', max);
    return max;
}

/* A short reply can consist entirely of the requested gap. That need
 * not be a repeat: the receiver asks for its first missing piece. */
static void check_gap_cursor(int lv, int overlap)
{
    car_frame_t *fr = car.txbuf;
    car.master = true;
    car.io.tx_read = some_read;
    open_block(&car, 16);
    car_sblock_t *s = &car.sb[0];
    TEST_ASSERT_EQUAL_INT(1, build_round(&car, 3, 1, 0, fr, 0));
    int next = s->next;
    TEST_ASSERT_EQUAL_INT(5, next);
    msg_t poll = {0}, data;
    poll.base = s->id;
    poll.gap = next - overlap;
    poll.need[0] = s->K - poll.gap;
    apply_need(&car, &poll);
    TEST_ASSERT_EQUAL_INT(1, build_round(&car, lv, 1, 1, fr, 0));
    TEST_ASSERT_TRUE(decode_data(fr->bytes, fr->len, &data, piece_of(&car)));
    int cursor = poll.gap;
    for (int i = 0; i < data.nseg; i++) {
        TEST_ASSERT_EQUAL_INT(cursor, data.seg[i].first);
        cursor += data.seg[i].count;
    }
    TEST_ASSERT_GREATER_THAN_INT(next, cursor);
    TEST_ASSERT_EQUAL_INT(cursor, s->next);
    TEST_ASSERT_EQUAL_INT(cursor, s->sent);
    TEST_ASSERT_EQUAL_INT(cursor - next, s->round_sent);
    car.pat_waiting = true;
    TEST_ASSERT_TRUE(tx_on_pattern(&car, CAR_PATTERN_ACK));
    TEST_ASSERT_EQUAL_INT(poll.need[0] - (cursor - next), s->need);
}

void test_mfsk_gap_advances_the_piece_cursor(void) { check_gap_cursor(1, 0); }
void test_gap_counts_only_the_fresh_suffix(void) { check_gap_cursor(3, 1); }

void test_a_failed_car_opens_no_block(void)
{
    car_io_t io;
    memset(&io, 0, sizeof(io));
    io.tx_pending = some_pending;
    io.tx_read = some_read;
    car_init(&car, &io, 4, 4);
    car.master = true;
    car_frame_t fr[8];
    car.failed = "could not allocate the compression models";
    TEST_ASSERT_EQUAL_INT(0, build_round(&car, 4, 1, 1, fr, 0));
    TEST_ASSERT_EQUAL_INT(0, car.nsb);
}

/* CLEANTXBUFFER (#803 review): with compression on, the car holds up to ~18 KB it has
 * read from the application and no block has taken.  A clean drops them, counted for the
 * host, and what is in the open blocks stays (it is on its way); BUFFER then covers
 * only the open blocks.  They have not reached the model, so the models stay equal. */
void test_a_clean_drops_the_bytes_held_for_compression(void)
{
    car_io_t io;
    memset(&io, 0, sizeof io);
    car_init(&car, &io, 4, 4);
    car.comp = true;
    car.nsb = 1;
    car.sb[0].app_len = 700;
    car.comp_len = 6000; car.comp_pos = 1500;
    TEST_ASSERT_EQUAL_size_t(700 + 4500, car_tx_inflight(&car));
    TEST_ASSERT_EQUAL_size_t(4500, car_drop_unopened(&car));
    TEST_ASSERT_EQUAL_size_t(700, car_tx_inflight(&car));
    TEST_ASSERT_EQUAL_size_t(0, car_drop_unopened(&car));     /* nothing left to drop */
    TEST_ASSERT_FALSE(unopened(&car));
    car.comp = false;
}

/* ---- compressed blocks stream (#803 review) ------------------------------------
 * A compressed block is a tag byte and a run of segments, [length u16][car_comp_encode's
 * output]; the receiver decodes and delivers a segment once its bytes have arrived in
 * order, instead of waiting for the whole block. */
static uint8_t g_got[8192];
static size_t g_got_len;
static void collect(void *ctx, const uint8_t *buf, size_t len)
{
    (void)ctx;
    if (g_got_len + len <= sizeof g_got) memcpy(g_got + g_got_len, buf, len);
    g_got_len += len;
}

/* Build `nseg` segments from `text` with a fresh model; fill `blk` (tag, segments) and
 * return its length; seg_end[i] is where segment i ends in blk. */
static size_t build_segments(const uint8_t *text, size_t n, int nseg, uint8_t *blk, size_t *seg_end,
                             size_t *raw_per_seg)
{
    void *m = car_comp_open();
    size_t pos = 1, off = 0;
    blk[0] = 1;
    for (int i = 0; i < nseg; i++) {
        size_t used = 0, cl = car_comp_encode(m, text + off, n - off, blk + pos + CAR_SEG_HDR, 120, &used);
        blk[pos] = (uint8_t)cl; blk[pos + 1] = (uint8_t)(cl >> 8);
        pos += CAR_SEG_HDR + cl; off += used;
        seg_end[i] = pos;
        raw_per_seg[i] = off;
    }
    car_comp_free(m);
    return pos;
}

static void rx_block(const uint8_t *blk, size_t len, int arrived, bool done)
{
    int P = piece_of(&car);
    car_rblock_t *r = &car.rb[car.rbase % CAR_WIN];
    memset(r, 0, sizeof *r);
    r->known = true; r->id = car.rbase;
    r->len = (int)len + BLOCK_CHECK;
    r->K = (r->len + P - 1) / P;
    for (int i = 0; i < arrived && i < r->K; i++) r->got[i] = true;
    for (size_t o = 0; o < len; o++) r->piece[o / P][o % P] = blk[o];
    r->done = done;
}

static void comp_rx_setup(void)
{
    car_io_t io;
    memset(&io, 0, sizeof io);
    io.deliver = collect;
    car_init(&car, &io, 4, 4);
    car.comp = true;
    car.comp_ds = car_comp_open();
    car.comp_app = malloc(CAR_COMP_READ_MAX);
    g_got_len = 0;
}
static void comp_rx_free(void)
{
    car_comp_free(car.comp_ds); car.comp_ds = NULL;
    free(car.comp_app); car.comp_app = NULL;
    car.comp = false;
}

static const char *PROSE = "The carousel sends a block as pieces, and the receiver delivers what arrives in order. "
    "A repair piece fills a gap, and a poll names the piece it still waits on. On a weak link a block is a minute of "
    "airtime, so what streams matters: an application that hears nothing for two minutes hangs up. "
    "This text is long enough to need several segments of a block, each coded on its own. ";

/* The first segment reaches the application before the rest of the block has arrived, and
 * only what has arrived in full: a segment waits for its last byte. */
void test_a_compressed_block_streams_by_segment(void)
{
    comp_rx_setup();
    car.io.block_key = 123;
    uint8_t receipt[CAR_RECEIPT_BYTES];
    const uint8_t *text = (const uint8_t *)PROSE;
    size_t n = strlen(PROSE), seg_end[3], raw[3];
    uint8_t blk[2048];
    size_t len = build_segments(text, n, 3, blk, seg_end, raw);
    int P = piece_of(&car);

    /* pieces up to just short of the first segment's end: nothing yet */
    int upto_short = (int)(seg_end[0] - 1) / P;            /* whole pieces covering < seg_end[0] */
    rx_block(blk, len, upto_short, false);
    deliver_in_order(&car);
    TEST_ASSERT_NULL(car_failed(&car));
    TEST_ASSERT_EQUAL_size_t(0, g_got_len);

    /* the piece that completes segment 0: exactly its bytes, none of the next */
    int upto0 = (int)((seg_end[0] + P - 1) / P);
    rx_block(blk, len, upto0, false);
    deliver_in_order(&car);
    TEST_ASSERT_EQUAL_size_t(raw[0], g_got_len);
    TEST_ASSERT_EQUAL_MEMORY(text, g_got, raw[0]);
    TEST_ASSERT_FALSE(car_write_receipt(&car, receipt));

    /* the rest, with the block done (the check has passed): all three, once, in order */
    rx_block(blk, len, (int)((len + P - 1) / P), true);
    car.rb[car.rbase % CAR_WIN].delivered = (int)seg_end[0] < (int)len ? (int)seg_end[0] : 1;
    deliver_in_order(&car);
    TEST_ASSERT_NULL(car_failed(&car));
    TEST_ASSERT_EQUAL_size_t(raw[2], g_got_len);
    TEST_ASSERT_EQUAL_MEMORY(text, g_got, raw[2]);
    TEST_ASSERT_TRUE(car_write_receipt(&car, receipt));
    TEST_ASSERT_EQUAL_UINT8(1, receipt[1]);
    comp_rx_free();
}

/* A bad segment ends the session cleanly and nothing is delivered after it: a length that
 * overruns the block, a zero length, and a block that ends inside a segment (a truncated
 * one).  The segments before the bad one were delivered, as stored bytes are. */
void test_a_bad_compressed_segment_fails_closed(void)
{
    const uint8_t *text = (const uint8_t *)PROSE;
    size_t n = strlen(PROSE), seg_end[3], raw[3];
    uint8_t blk[2048];
    for (int variant = 0; variant < 4; variant++) {
        comp_rx_setup();
        size_t len = build_segments(text, n, 3, blk, seg_end, raw);
        size_t bad_at = seg_end[0];                        /* the second segment's length field */
        if (variant == 0 || variant == 3) { blk[bad_at] = 0xFF; blk[bad_at + 1] = 0x7F; }   /* overruns the block */
        if (variant == 1) { blk[bad_at] = 0; blk[bad_at + 1] = 0; }          /* zero length */
        if (variant == 2) len = seg_end[1] - 3;                              /* cut inside segment 1 */
        int P = piece_of(&car);
        /* variant 3: the block has not completed -- every piece is in, but not decoded as done --
         * and the bad length must fail it now, not wait for a block that cannot finish */
        rx_block(blk, len, (int)((len + P - 1) / P), variant != 3);
        deliver_in_order(&car);
        char what[64];
        snprintf(what, sizeof what, "variant %d did not fail the session", variant);
        TEST_ASSERT_NOT_NULL_MESSAGE(car_failed(&car), what);
        snprintf(what, sizeof what, "variant %d delivered past the bad segment", variant);
        TEST_ASSERT_EQUAL_size_t_MESSAGE(raw[0], g_got_len, what);   /* segment 0 only */
        TEST_ASSERT_EQUAL_MEMORY(text, g_got, raw[0]);
        comp_rx_free();
    }
}

/* An application with more queued than the car reads at once. */
static size_t g_left;
static size_t read_noise(void *ctx, uint8_t *buf, size_t max)
{
    static uint32_t x = 2463534242u;
    size_t n = g_left < max ? g_left : max;
    (void)ctx;
    for (size_t i = 0; i < n; i++) { x ^= x << 13; x ^= x >> 17; x ^= x << 5; buf[i] = (uint8_t)x; }
    g_left -= n;
    return n;
}

/* While the application has more, a block of what does not compress is full, at
 * any size: the car's buffer is topped up before each.  Refilled only once
 * empty, every 9th block of 96 pieces carried 40 bytes (#841 review). */
void test_a_block_is_full_while_the_application_has_more(void)
{
    static const int ks[] = { 8, 21, 96 };
    for (size_t k = 0; k < sizeof ks / sizeof *ks; k++) {
        car_io_t io;
        memset(&io, 0, sizeof io);
        io.tx_read = read_noise;
        car_init(&car, &io, 4, 4);
        TEST_ASSERT_TRUE(car_set_comp(&car, true));
        const size_t total = 60000, room = (size_t)ks[k] * (size_t)piece_of(&car) - BLOCK_CHECK - 1;
        size_t sent = 0;
        g_left = total;
        while (sent < total) {
            car.nsb = 0;
            open_block(&car, ks[k]);
            TEST_ASSERT_NULL(car_failed(&car));
            TEST_ASSERT_EQUAL_INT(1, car.nsb);
            TEST_ASSERT_EQUAL_size_t(total - sent < room ? total - sent : room, (size_t)car.sb[0].app_len);
            sent += (size_t)car.sb[0].app_len;
        }
        car.nsb = 0;
        open_block(&car, ks[k]);                       /* nothing left: no block */
        TEST_ASSERT_EQUAL_INT(0, car.nsb);
        car_set_comp(&car, false);
    }
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_small_message_leaves_a_failing_rung);
    RUN_TEST(test_small_message_stays_on_a_rung_that_delivers);
    RUN_TEST(test_small_message_skips_a_gated_rung);
    RUN_TEST(test_larger_message_keeps_the_loss_margin);
    RUN_TEST(test_short_message_does_not_probe_a_marginal_rung);
    RUN_TEST(test_probe_stays_with_room_or_a_long_backlog);
    RUN_TEST(test_a_large_backlog_is_not_guessed_short);
    RUN_TEST(test_the_floor_still_probes_up);
    RUN_TEST(test_buffer_counts_the_bytes_held_for_compression);
    RUN_TEST(test_an_unknown_compression_tag_fails_the_session);
    RUN_TEST(test_mfsk_gap_advances_the_piece_cursor);
    RUN_TEST(test_gap_counts_only_the_fresh_suffix);
    RUN_TEST(test_a_failed_car_opens_no_block);
    RUN_TEST(test_a_clean_drops_the_bytes_held_for_compression);
    RUN_TEST(test_a_compressed_block_streams_by_segment);
    RUN_TEST(test_a_bad_compressed_segment_fails_closed);
    RUN_TEST(test_a_block_is_full_while_the_application_has_more);
    return UNITY_END();
}
