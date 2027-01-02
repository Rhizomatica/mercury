/* The control plane's codec (modem_ctl.c): fed one stream, it returns a frame
 * of the control mode and a short control frame, each exactly, CRC-gated, and
 * transmits the control mode.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "unity.h"
#include "modem_ctl.h"
#include "modem_psk.h"
#include "freedv_api.h"
#include "arq_protocol.h"

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static const modem_backend_t *be = &modem_backend_ctl, *pk = &modem_backend_psk;
static void *ctx, *psk;

void setUp(void)    { ctx = be->open(FREEDV_MODE_DATAC16); psk = pk->open(MERCURY_MODE_PSKC); TEST_ASSERT_NOT_NULL(ctx); TEST_ASSERT_NOT_NULL(psk); be->configure(ctx, 1, 0); }
void tearDown(void) { be->close(ctx); pk->close(psk); }

static uint64_t s_rng = 0x9E3779B97F4A7C15ULL;
static double uni(void) { s_rng ^= s_rng << 13; s_rng ^= s_rng >> 7; s_rng ^= s_rng << 17; return (double)(s_rng >> 11) / 9007199254740992.0; }
static double gauss(void) { return sqrt(-2.0 * log(uni() + 1e-300)) * cos(2.0 * M_PI * uni()); }

static void frame(uint8_t *f, int bytes, int k)
{
    for (int i = 0; i < bytes - 2; i++) f[i] = (uint8_t)(i * 11 + k);
    uint16_t crc = freedv_gen_crc16(f, bytes - 2);
    f[bytes - 2] = (uint8_t)(crc >> 8);
    f[bytes - 1] = (uint8_t)crc;
}

/* Append codec's burst for f, then silence, to pb at *n. */
static void burst(const modem_backend_t *b, void *c, const uint8_t *f, int16_t *pb, int *n, int gap)
{
    int16_t *tmp = malloc(sizeof(int16_t) * 2 * (size_t)b->n_tx_samples(c) + 65536);
    int k = b->preamble_tx(c, tmp);
    k += b->rawdata_tx(c, tmp + k, f);
    k += b->postamble_tx(c, tmp + k);
    memcpy(pb + *n, tmp, sizeof(int16_t) * (size_t)k);
    *n += k + gap;
    free(tmp);
}

void test_ctl_hears_both(void)
{
    int bytes = be->bits_per_frame(ctx) / 8;
    TEST_ASSERT_EQUAL_INT(bytes, pk->bits_per_frame(psk) / 8);
    uint8_t a[64], b[64], got[64];
    frame(a, bytes, 1);
    frame(b, bytes, 2);
    int cap = 8000 * 20, n = 4000;
    int16_t *pb = calloc((size_t)cap, sizeof(int16_t));
    burst(be, ctx, a, pb, &n, 8000);     /* the control mode, from the wrapper itself */
    burst(pk, psk, b, pb, &n, 8000);     /* the short control frame */
    for (int i = 0; i < cap; i++) {
        double v = pb[i] * 0.5 + 200.0 * gauss();
        pb[i] = (int16_t)lrint(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
    }
    int seen_a = 0, seen_b = 0;
    for (int off = 0; off < cap;) {
        /* An old or badly delayed notification must leave both decoders alone. */
        modem_ctl_after_psk3(ctx, -2001);
        modem_ctl_after_psk3(ctx, 4000);
        int nin = be->nin(ctx);
        if (off + nin > cap) break;
        int k = be->rawdata_rx(ctx, got, pb + off);
        off += nin;
        /* each frame as the mode it came on; what TX reads stays the control mode */
        if (k == bytes && !memcmp(got, a, (size_t)bytes)) { seen_a++; TEST_ASSERT_EQUAL_INT(FREEDV_MODE_DATAC16, be->rx_mode(ctx)); }
        if (k == bytes && !memcmp(got, b, (size_t)bytes)) { seen_b++; TEST_ASSERT_EQUAL_INT(MERCURY_MODE_PSKC, be->rx_mode(ctx)); }
        TEST_ASSERT_EQUAL_INT(FREEDV_MODE_DATAC16, be->get_mode(ctx));
    }
    free(pb);
    TEST_ASSERT_EQUAL_INT(1, seen_a);
    TEST_ASSERT_EQUAL_INT(1, seen_b);
}

/* The always-on control receiver must re-acquire within the gap in a
 * repeated DISCONNECT. No flush, retune or second PTT between copies. */
void test_ctl_hears_both_disconnect_copies(void)
{
    enum { bytes = ARQ_CONTROL_FRAME_SIZE + 2, cap = 12 * 8000 };
    TEST_ASSERT_EQUAL_INT(bytes, be->bits_per_frame(ctx) / 8);
    uint8_t f[2][bytes] = {{0}}, got[64];
    int16_t *pb = calloc(cap, sizeof(*pb));
    TEST_ASSERT_NOT_NULL(pb);
    int n = 4000;
    for (int i = 0; i < 2; i++) {
        f[i][ARQ_HDR_SESSION_IDX] = 4;
        f[i][ARQ_HDR_SUBTYPE_IDX] = ARQ_SUBTYPE_DISCONNECT;
        f[i][ARQ_HDR_FLAGS_IDX] = i ? 0 : ARQ_DISCONNECT_MORE;
        uint16_t crc = freedv_gen_crc16(f[i], bytes - 2);
        f[i][bytes - 2] = (uint8_t)(crc >> 8);
        f[i][bytes - 1] = (uint8_t)crc;
        burst(be, ctx, f[i], pb, &n, 8 * ARQ_DISCONNECT_GAP_MS);
    }
    int seen = 0;
    for (int off = 0; off < cap;) {
        int nin = be->nin(ctx);
        if (off + nin > cap) break;
        int k = be->rawdata_rx(ctx, got, pb + off);
        off += nin;
        if (k != bytes) continue;
        TEST_ASSERT_LESS_THAN_INT(2, seen);
        TEST_ASSERT_EQUAL_UINT8_ARRAY(f[seen], got, bytes);
        seen++;
    }
    free(pb);
    TEST_ASSERT_EQUAL_INT(2, seen);
}

/* A short frame cut by a flush (our keydown starting part-way into it) is
 * dropped, not completed by the audio after it as a fresh frame: decoded
 * 10/10 at every cut from 50 to 90 % before the flush reached the short
 * frame's receiver (#629 review).  The control mode's rxbuf stays. */
void test_ctl_flush_drops_a_cut_short_frame(void)
{
    TEST_ASSERT_NOT_NULL(be->flush);
    int bytes = be->bits_per_frame(ctx) / 8;
    uint8_t b[64], got[64];
    frame(b, bytes, 3);
    int cap = 8000 * 12, n = 4000;
    int16_t *pb = calloc((size_t)cap, sizeof(int16_t));
    burst(pk, psk, b, pb, &n, 8000);
    int len = n - 8000 - 4000;
    for (int pct = 50; pct <= 90; pct += 10) {
        int cut = 4000 + len * pct / 100, seen = 0, flushed = 0;
        void *c = be->open(FREEDV_MODE_DATAC16);
        be->configure(c, 1, 0);
        for (int off = 0; off < cap;) {
            int nin = be->nin(c);
            if (off + nin > cap) break;
            int16_t chunk[8192];
            for (int i = 0; i < nin; i++) {
                double v = (off + i < cut ? pb[off + i] * 0.5 : 0.0) + 200.0 * gauss();
                chunk[i] = (int16_t)lrint(v);
            }
            if (!flushed && off >= cut) { be->flush(c); flushed = 1; }
            int k = be->rawdata_rx(c, got, chunk);
            off += nin;
            if (k == bytes && !memcmp(got, b, (size_t)bytes)) seen++;
        }
        be->close(c);
        TEST_ASSERT_EQUAL_INT_MESSAGE(0, seen, "a cut short frame decoded after the flush");
    }
    free(pb);
}

/* This PSK3 payload makes the DATAC16 receiver acquire the tail as
 * control. Without the payload notification it reports sync 159 ms
 * later and misses even a clean DATAC16 reply starting at the tail. */
static void psk3_then_control(int gap_ms, int notify_ms)
{
    void *p = pk->open(MERCURY_MODE_PSK3);
    TEST_ASSERT_NOT_NULL(p);
    pk->configure(p, 1, 0);
    uint8_t a[512], b[64], got[512];
    int data = pk->bits_per_frame(p) / 8, bytes = be->bits_per_frame(ctx) / 8;
    TEST_ASSERT_TRUE(data <= (int)sizeof(a) && bytes <= (int)sizeof(b));
    frame(a, data, 1);
    frame(b, bytes, 20);
    const uint16_t seed = 0x75b1;
    a[data - 2] ^= seed >> 8; a[data - 1] ^= (uint8_t)seed;
    b[bytes - 2] ^= seed >> 8; b[bytes - 1] ^= (uint8_t)seed;
    int cap = 8000 * 12, n = 8083;
    int16_t *pb = calloc((size_t)cap, sizeof(int16_t));
    TEST_ASSERT_NOT_NULL(pb);
    burst(pk, p, a, pb, &n, gap_ms > 0 ? 8 * gap_ms : 0);
    if (gap_ms >= 0) burst(be, ctx, b, pb, &n, 0);
    uint64_t before = s_rng;
    s_rng = 312958;
    for (int i = 0; i < cap; i++)
        pb[i] = (int16_t)lrint(pb[i] * 0.5 + 300.0 * gauss());
    s_rng = before;

    pk->set_crc_seed(p, seed, 0);
    pk->unsync(p);
    int end = 0;
    for (int off = 0; off < cap;) {
        int nin = pk->nin(p);
        if (off + nin > cap) break;
        int k = pk->rawdata_rx(p, got, pb + off);
        off += nin;
        if (k) {
            TEST_ASSERT_EQUAL_INT(data, k);
            TEST_ASSERT_EQUAL_MEMORY(a, got, data);
            TEST_ASSERT_TRUE(pk->rx_crc_seeded(p));
            end = off;
            break;
        }
    }
    pk->close(p);
    TEST_ASSERT_NOT_EQUAL(0, end);

    be->set_crc_seed(ctx, seed, 0);
    be->unsync(ctx);
    int heard = 0, first = 0, steps = 0;
    for (int off = 0; off < cap;) {
        TEST_ASSERT_TRUE(++steps < 600);
        int nin = be->nin(ctx);
        if (off + nin >= end + notify_ms * 8) {
            modem_ctl_after_psk3(ctx, off - end);
            nin = be->nin(ctx);
        }
        if (off + nin > cap) break;
        int k = be->rawdata_rx(ctx, got, pb + off);
        off += nin;
        int sync = 0;
        float snr;
        be->get_stats(ctx, &sync, &snr);
        if (sync && !first && off > end + notify_ms * 8) first = off - end;
        if (k) {
            TEST_ASSERT_EQUAL_INT(bytes, k);
            TEST_ASSERT_EQUAL_MEMORY(b, got, bytes);
            TEST_ASSERT_EQUAL_INT(FREEDV_MODE_DATAC16, be->rx_mode(ctx));
            heard++;
        }
    }
    free(pb);
    TEST_ASSERT_EQUAL_INT(gap_ms < 0 ? 0 : 1, heard);
    if (gap_ms < 0) TEST_ASSERT_EQUAL_INT(0, first);
    else TEST_ASSERT_TRUE(first > 250 * 8 && first <= 700 * 8);
}

void test_ctl_releases_psk3_tail(void) { psk3_then_control(-1, 20); }
void test_ctl_keeps_immediate_reply(void) { psk3_then_control(0, 20); }
void test_ctl_keeps_delayed_reply(void) { psk3_then_control(300, 20); }
/* The false lock has already advanced by the time the payload reports. */
void test_ctl_late_notice_keeps_reply(void) { psk3_then_control(0, 180); }

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_ctl_hears_both);
    RUN_TEST(test_ctl_hears_both_disconnect_copies);
    RUN_TEST(test_ctl_flush_drops_a_cut_short_frame);
    RUN_TEST(test_ctl_releases_psk3_tail);
    RUN_TEST(test_ctl_keeps_immediate_reply);
    RUN_TEST(test_ctl_keeps_delayed_reply);
    RUN_TEST(test_ctl_late_notice_keeps_reply);
    return UNITY_END();
}
