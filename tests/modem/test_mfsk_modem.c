/* MFSK modem-backend round-trip: TX a frame through the vtable, assemble the
 * passband burst, feed it to the RX in nin-sized chunks (as the modem RX funnel
 * does), and require the exact frame back — CRC-gated, like FreeDV. Also checks
 * that pure noise never false-decodes.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "unity.h"
#include "modem_mfsk.h"
#include "freedv_api.h"
#include "bench_common.h"
#include "watterson.h"
#include "mercury_prng.h"
#include "ht_coeff.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

/* Where the MFSK tones sit: the centre of every codec2 mode. */
#define MFSK_CENTRE_HZ 1500.0

static const modem_backend_t *be;
static void *ctx;

void setUp(void)   { be = &modem_backend_mfsk; ctx = be->open(MERCURY_MODE_MFSK); TEST_ASSERT_NOT_NULL(ctx); }
void tearDown(void){ be->close(ctx); }

/* deterministic PRNG */
/* 64 bits on every build: as unsigned long it was 32 on i386, where this
 * xorshift64 then drew uniforms of ~2^-32 and gauss() noise ~16 dB above the
 * level asked for -- the -7 dB sync tests failed only there. */
static uint64_t s_rng = 0x9E3779B97F4A7C15ULL;
static int coin(void){ s_rng ^= s_rng<<13; s_rng ^= s_rng>>7; s_rng ^= s_rng<<17; return (int)(s_rng & 1); }

/* Feed a passband buffer to rawdata_rx in nin-sized chunks; return bytes on the
 * call that decodes a frame (0 if none over the whole buffer). */
static int feed_and_decode(int16_t *pb, int total, uint8_t *out)
{
    int nin = be->nin(ctx);
    for (int off = 0; off + nin <= total; off += nin)
    {
        int n = be->rawdata_rx(ctx, out, &pb[off]);
        if (n > 0) return n;
    }
    return 0;
}

/* One synthetic burst from a CCIR Good session, seed 1022, -6 dB.
 * The old receiver returned 70 wrong bytes with a valid seeded CRC16
 * despite failing 203 of 800 checks. Recreate it without a recording.
 * Small platform differences may change the bad candidate: dropping
 * the burst or recovering it exactly are both valid. */
void test_mfsk_modem_fade_must_not_deliver_a_false_frame(void)
{
    enum { LEAD = 1600, TAIL = 16000, AT = 237920 * 8, NS = 104960, SEED = 1022 };
    static int16_t tx[NS + 8192], samples[LEAD + NS + TAIL];
    static COMP z[NS];
    uint8_t frame[100] = {7, 0x32, 0x20, 0x24, 255, 255, 255, 255, 255, 255, 255, 255, 0x41, 0, 0x1d};
    uint16_t seed = 23740, crc = freedv_gen_crc16(frame, 98) ^ seed;
    frame[98] = crc >> 8; frame[99] = crc;
    TEST_ASSERT_EQUAL_INT(800, be->bits_per_frame(ctx));
    be->configure(ctx, 1, 0);
    int n = be->preamble_tx(ctx, tx);
    n += be->rawdata_tx(ctx, tx + n, frame);
    n += be->postamble_tx(ctx, tx + n);
    TEST_ASSERT_EQUAL_INT(NS, n);

    /* Advance through the bench's 20 s warmup and to the burst at
     * 237.920 s. The Hilbert delay is part of the continuous channel. */
    watterson_t w;
    TEST_ASSERT_EQUAL_INT(0, watterson_init(&w, 8000));
    TEST_ASSERT_TRUE(watterson_apply_preset(&w, watterson_preset_find("ccir-good")) >= 0);
    watterson_set_noise(&w, -200);
    watterson_seed(&w, SEED * 12345u + 6789u);
    for (int left = 20 * 8000 + AT; left > 0; left -= 1600) {
        COMP silence[1600] = {{0}};
        watterson_process(&w, silence, left > 1600 ? 1600 : left);
    }
    memset(z, 0, sizeof(z));
    for (int i = 0; i < n; ++i)
        for (int k = 0; k < HT_N && k <= i; ++k) {
            float x = tx[i - k] * (1.5849 * 0.0498186);
            z[i].real += x * ht_coeff[k].real;
            z[i].imag += x * ht_coeff[k].imag;
        }
    watterson_process(&w, z, n);
    watterson_dispose(&w);

    bench_rng noise;
    bench_rng_seed(&noise, (SEED + 65537ULL) * 123467ULL + AT);
    double sigma = 32768 * .025 / sqrt(.75) * pow(10, .3);
    for (int i = 0; i < LEAD + NS + TAIL; ++i) {
        double s = i < LEAD || i >= LEAD + NS ? 0 : z[i - LEAD].real;
        double v = s + sigma * bench_rng_gauss(&noise);
        samples[i] = (int16_t)lrint(fmin(32767, fmax(-32768, v)));
    }
    be->set_crc_seed(ctx, seed, 0);
    be->unsync(ctx);
    uint8_t out[100];
    int got = feed_and_decode(samples, LEAD + NS + TAIL, out);
    if (got) {
        TEST_ASSERT_EQUAL_INT(100, got);
        TEST_ASSERT_EQUAL_MEMORY(frame, out, 98);
    }
}

void test_mfsk_modem_roundtrip(void)
{
    int bytes = be->bits_per_frame(ctx) / 8;      /* 100 */
    int ndata = be->n_tx_samples(ctx);
    TEST_ASSERT_EQUAL_INT(100, bytes);

    /* Build a frame: 98 payload bytes + CRC16 in the last 2 (as send_modulated_data does). */
    uint8_t *frame = malloc(bytes);
    for (int i = 0; i < bytes - 2; i++) frame[i] = (uint8_t)(i * 5 + 1);
    uint16_t crc = freedv_gen_crc16(frame, bytes - 2);
    frame[bytes - 2] = crc >> 8; frame[bytes - 1] = crc & 0xff;

    /* TX preamble + data + postamble into one passband buffer, with silence gaps. */
    int cap = ndata * 2 + 40000;
    int16_t *pre = calloc(cap, 2), *dat = calloc(cap, 2), *post = calloc(cap, 2);
    int np = be->preamble_tx(ctx, pre);
    int nd = be->rawdata_tx(ctx, dat, frame);
    int ns = be->postamble_tx(ctx, post);
    TEST_ASSERT_EQUAL_INT(ndata, nd);

    int gap = 1200;
    int total = gap + np + nd + ns + gap;
    int16_t *pb = calloc(total, 2);
    int p = gap;
    memcpy(pb + p, pre,  (size_t)np * 2); p += np;
    memcpy(pb + p, dat,  (size_t)nd * 2); p += nd;
    memcpy(pb + p, post, (size_t)ns * 2); p += ns;

    uint8_t *out = calloc(bytes, 1);
    int n = feed_and_decode(pb, total, out);
    TEST_ASSERT_EQUAL_INT(bytes, n);              /* decoded, CRC-valid */
    TEST_ASSERT_EQUAL_MEMORY(frame, out, bytes);  /* exact bytes back */

    free(frame); free(pre); free(dat); free(post); free(pb); free(out);
}

/* ACCEPT fallback can arm/disarm the CALL listener in the middle of
 * either kind of burst. Only the CRC policy at decode time should change. */
void test_mfsk_modem_call_listener_changes_seed_mid_burst(void)
{
    const int modes[] = { MERCURY_MODE_MFSK, MERCURY_MODE_MFSK_N32 };
    const uint16_t seed = 0x5a34;
    const struct { uint16_t sent, before, after; int expect; } cases[] = {
        {    0,    0, seed, 1 }, /* plain CALL while arming */
        {    0, seed,    0, 1 }, /* plain CALL while disarming */
        { seed,    0, seed, 1 }, /* first floor round */
        { seed, seed,    0, 0 }, /* expired */
        { seed, seed, 1234, 0 }, /* replaced */
    };
    for (size_t m = 0; m < sizeof modes / sizeof modes[0]; m++)
    {
        be->close(ctx);
        ctx = be->open(modes[m]);
        TEST_ASSERT_NOT_NULL(ctx);
        uint8_t frame[100], out[100];
        TEST_ASSERT_EQUAL_INT(sizeof frame * 8, be->bits_per_frame(ctx));
        for (int i = 0; i < 98; i++) frame[i] = (uint8_t)(i * 5 + 1);
        int nin = be->nin(ctx);
        int cap = be->n_tx_samples(ctx) * 2 + 40000;
        int16_t *pb = calloc(cap, sizeof(*pb));
        TEST_ASSERT_NOT_NULL(pb);
        for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++)
        {
            uint16_t crc = freedv_gen_crc16(frame, 98) ^ cases[i].sent;
            frame[98] = crc >> 8; frame[99] = crc;
            int n = 2 * nin;
            n += be->preamble_tx(ctx, pb + n);
            n += be->rawdata_tx(ctx, pb + n, frame);
            n += be->postamble_tx(ctx, pb + n);
            n += 6 * nin;
            TEST_ASSERT_TRUE(n <= cap);
            int split = n / (2 * nin) * nin;
            be->unsync(ctx);
            be->set_crc_seed(ctx, cases[i].before, 1);
            TEST_ASSERT_EQUAL_INT(0, feed_and_decode(pb, split, out));
            be->set_crc_seed(ctx, cases[i].after, 1);
            int got = feed_and_decode(pb + split, n - split, out);
            TEST_ASSERT_EQUAL_INT(cases[i].expect ? sizeof frame : 0, got);
            if (!got) continue;
            TEST_ASSERT_EQUAL_MEMORY(frame, out, sizeof frame);
            TEST_ASSERT_EQUAL_INT(cases[i].sent != 0, be->rx_crc_seeded(ctx));
        }
        free(pb);
    }
}

/* Head-clip recovery: a burst whose PREAMBLE was lost (the fragile head of a
 * half-duplex burst — far end still keyed / AGC settling / T-R turnaround) must
 * still decode by anchoring on the POSTAMBLE at the tail.  Without the postamble
 * fallback this returns 0 (the sole preamble anchor is gone), which stalled the
 * -x sock transfer at the MFSK floor: the ISS's first data burst was clipped by
 * the connect turnaround and lost to a full ACK-timeout retransmit. */
void test_mfsk_modem_preamble_clipped_recovers_via_postamble(void)
{
    int bytes = be->bits_per_frame(ctx) / 8;
    int nin   = be->nin(ctx);                     /* Nofdm */

    uint8_t *frame = malloc(bytes);
    for (int i = 0; i < bytes - 2; i++) frame[i] = (uint8_t)(i * 7 + 3);
    uint16_t crc = freedv_gen_crc16(frame, bytes - 2);
    frame[bytes - 2] = crc >> 8; frame[bytes - 1] = crc & 0xff;

    int cap = be->n_tx_samples(ctx) * 2 + 40000;
    int16_t *dat = calloc(cap, 2), *post = calloc(cap, 2);
    int nd = be->rawdata_tx(ctx, dat, frame);     /* data symbols  */
    int ns = be->postamble_tx(ctx, post);         /* postamble only — NO preamble */

    /* [lead gap | data | postamble | trail gap] — preamble deliberately omitted.
     * Kept within the RX window (rxcap ~ one burst + slack) so data+postamble
     * are both resident when the search fires. */
    int lead = 2 * nin, trail = 6 * nin;
    int total = lead + nd + ns + trail;
    int16_t *pb = calloc(total, 2);
    int p = lead;
    memcpy(pb + p, dat,  (size_t)nd * 2); p += nd;
    memcpy(pb + p, post, (size_t)ns * 2); p += ns;

    uint8_t *out = calloc(bytes, 1);
    int n = feed_and_decode(pb, total, out);
    TEST_ASSERT_EQUAL_INT(bytes, n);              /* recovered despite the clipped head */
    TEST_ASSERT_EQUAL_MEMORY(frame, out, bytes);

    free(frame); free(dat); free(post); free(pb); free(out);
}

/* Feed like the LIVE RX funnel does, not like a tidy test: 880-sample chunks
 * (modem.c's shared capture chunk, not this decoder's nin), and an arbitrary
 * amount of prior audio ahead of the burst.  Returns bytes on the call that
 * decodes, 0 if the whole buffer passes without one. */
static int feed_live_shaped(int16_t *pb, int total, uint8_t *out, int chunk)
{
    int nin = be->nin(ctx);
    /* Mirror rx_decoder_consume_chunk: accumulate, drain in nin-sized pieces,
     * and CARRY THE REMAINDER.  chunk (880) is not a multiple of nin (320), so
     * a loop that just walks the chunk in nin steps would silently discard 240
     * samples of every 880 and corrupt the waveform. */
    int16_t *acc = calloc((size_t)chunk + nin, sizeof(int16_t));
    int held = 0, ret = 0;
    for (int off = 0; off + chunk <= total && !ret; off += chunk)
    {
        memcpy(acc + held, &pb[off], (size_t)chunk * sizeof(int16_t));
        held += chunk;
        while (held >= nin)
        {
            int n = be->rawdata_rx(ctx, out, acc);
            held -= nin;
            if (held > 0) memmove(acc, acc + nin, (size_t)held * sizeof(int16_t));
            if (n > 0) { ret = n; break; }
        }
    }
    free(acc);
    return ret;
}

/* Build [preroll | preamble | data | postamble | trail] and try to decode.
 * preroll_syms is the prior audio ahead of the burst, in OFDM symbols. */
static int decode_with_preroll(int preroll_syms, int trail_syms, int chunk,
                               uint8_t **frame_out, uint8_t **out_out)
{
    int bytes = be->bits_per_frame(ctx) / 8;
    int nin   = be->nin(ctx);
    int ndata = be->n_tx_samples(ctx);

    uint8_t *frame = malloc(bytes);
    for (int i = 0; i < bytes - 2; i++) frame[i] = (uint8_t)(i * 11 + 5);
    uint16_t crc = freedv_gen_crc16(frame, bytes - 2);
    frame[bytes - 2] = crc >> 8; frame[bytes - 1] = crc & 0xff;

    int cap = ndata * 2 + 40000;
    int16_t *pre = calloc(cap, 2), *dat = calloc(cap, 2), *post = calloc(cap, 2);
    int np = be->preamble_tx(ctx, pre);
    int nd = be->rawdata_tx(ctx, dat, frame);
    int ns = be->postamble_tx(ctx, post);

    int preroll = preroll_syms * nin;
    /* Trailing audio matters as much as leading.  A radio does not stop
     * feeding the decoder when the burst ends -- silence keeps arriving and
     * keeps sliding the window, which is exactly what the ALSA/PulseAudio
     * paths do and what the FIFO harness does NOT (it only moves bytes while
     * someone transmits, so a burst sits in an otherwise empty window).  Feed
     * a burst's worth of trailing audio so the decoder has to hold the burst
     * while the window walks past it. */
    int trail   = trail_syms * nin;
    int total   = preroll + np + nd + ns + trail;
    int16_t *pb = calloc((size_t)total, 2);
    /* Prior audio is quiet but not digitally silent — a real receiver is never
     * fed exact zeros, and an all-zero preroll would flatter the sync search. */
    for (int i = 0; i < preroll; i++) pb[i] = (int16_t)(coin() ? 12 : -12);
    int p = preroll;
    memcpy(pb + p, pre,  (size_t)np * 2); p += np;
    memcpy(pb + p, dat,  (size_t)nd * 2); p += nd;
    memcpy(pb + p, post, (size_t)ns * 2); p += ns;

    uint8_t *out = calloc(bytes, 1);
    int n = feed_live_shaped(pb, total, out, chunk);

    free(pre); free(dat); free(post); free(pb);
    *frame_out = frame; *out_out = out;
    return n;
}

/* THE LIVE CASE.  On the air a burst never arrives 2 symbols into the receiver's
 * window: the IRS has been listening for seconds — through the CALL, its own
 * ACCEPT, the turnaround — so the data burst lands after a long stretch of prior
 * audio.  Measured on loopsim, that put the preamble at sample 101085 of a
 * 107520-sample window needing 204765, so it was detected (metric 0.889 against
 * a 0.168 noise floor) and could never be demodulated: fits=0, forever, and the
 * transfer delivered 0 bytes while -x sock (virtual clock, no deadline) passed.
 *
 * Residency is the contract being pinned here: a burst that has fully arrived
 * must be decodable regardless of how much audio preceded it. */
void test_mfsk_modem_decodes_after_long_preroll(void)
{
    /* Sweep the prior-audio length across and beyond one RX window.  A burst
     * that has fully arrived must decode at every one of these: on the air the
     * IRS has no control over how long it listened before the ISS keyed. */
    static const int preroll_syms[] = { 2, 40, 120, 240, 320, 400, 640 };
    int bytes = be->bits_per_frame(ctx) / 8;
    int failures = 0;

    for (unsigned i = 0; i < sizeof(preroll_syms)/sizeof(preroll_syms[0]); i++)
    {
        /* Fresh decoder per point: state must not carry between bursts. */
        be->close(ctx);
        ctx = be->open(MERCURY_MODE_MFSK);
        TEST_ASSERT_NOT_NULL(ctx);

        uint8_t *frame = NULL, *out = NULL;
        int n = decode_with_preroll(preroll_syms[i], 8, 880, &frame, &out);
        int ok = (n == bytes) && (memcmp(frame, out, (size_t)bytes) == 0);
        if (!ok) failures++;
        printf("  preroll %4d symbols (%6.2f s): %s\n", preroll_syms[i],
               preroll_syms[i] * (double)be->nin(ctx) / 8000.0,
               ok ? "decoded" : "NO DECODE");
        free(frame); free(out);
    }
    TEST_ASSERT_EQUAL_INT(0, failures);
}

/* Same burst, negligible preroll: isolates residency from everything else.  If
 * this passes while the test above fails, the waveform and the decoder are fine
 * and only the window bookkeeping is wrong. */
void test_mfsk_modem_decodes_with_short_preroll(void)
{
    uint8_t *frame = NULL, *out = NULL;
    int bytes = be->bits_per_frame(ctx) / 8;
    int n = decode_with_preroll(2, 8, 880, &frame, &out);
    TEST_ASSERT_EQUAL_INT(bytes, n);
    TEST_ASSERT_EQUAL_MEMORY(frame, out, bytes);
    free(frame); free(out);
}

/* The modulator must not clip its own output.
 *
 * 32-carrier OFDM has a high peak-to-average ratio and MFSK_TXAMP is applied
 * straight to the IFFT output, so a value chosen by eye put the true peak at
 * 42426 against a 32767 rail: mfsk_emit() hard-clipped 45% of every payload and
 * PAPR collapsed to 1.9 dB.  The round-trip test still passed, because TX and
 * RX both saw the same deterministic distortion -- but on the air the burst
 * never decoded.  Assert headroom on the SAMPLES, which is the thing that was
 * actually wrong, and leave room for the operator's TX gain on top. */
/* THE RADIO CASE: a burst arrives in the middle of continuously flowing audio.
 * Silence before it AND after it, so the window keeps sliding once the burst is
 * complete.  On the air (ALSA, PulseAudio) this is the normal situation and the
 * transfer stalls after a single frame; the FIFO harness never exercises it
 * because it carries no idle audio at all. */
void test_mfsk_modem_decodes_burst_in_continuous_audio(void)
{
    static const int trail_syms[] = { 8, 40, 120, 240, 400 };
    int bytes = be->bits_per_frame(ctx) / 8;
    int failures = 0;

    for (unsigned i = 0; i < sizeof(trail_syms)/sizeof(trail_syms[0]); i++)
    {
        be->close(ctx);
        ctx = be->open(MERCURY_MODE_MFSK);
        TEST_ASSERT_NOT_NULL(ctx);

        uint8_t *frame = NULL, *out = NULL;
        int n = decode_with_preroll(40, trail_syms[i], 880, &frame, &out);
        int ok = (n == bytes) && (memcmp(frame, out, (size_t)bytes) == 0);
        if (!ok) failures++;
        printf("  trailing audio %4d symbols (%6.2f s): %s\n", trail_syms[i],
               trail_syms[i] * (double)be->nin(ctx) / 8000.0,
               ok ? "decoded" : "NO DECODE");
        free(frame); free(out);
    }
    TEST_ASSERT_EQUAL_INT(0, failures);
}

/* A SECOND burst, after the window has filled and started sliding.
 *
 * Live, the first burst decodes and every retransmission after it fails: the
 * successes all have a partly-filled window (bf_len 154849), the failures all
 * have a full one (bf_len 211169, i.e. sliding).  Everything the decoder
 * reports looks right on the failures -- preamble found, metric 0.891, payload
 * resident -- and the CRC still fails, which is the signature of the buffer
 * bookkeeping being wrong once samples start being dropped off the front, not
 * of a channel problem.
 *
 * One burst is never enough to catch that.  This feeds two, with enough audio
 * between them to fill and wrap the window. */
void test_mfsk_modem_decodes_second_burst_after_window_wraps(void)
{
    int bytes = be->bits_per_frame(ctx) / 8;
    int nin   = be->nin(ctx);
    int cap   = be->n_tx_samples(ctx) + 40000;

    uint8_t *frame = malloc(bytes);
    for (int i = 0; i < bytes - 2; i++) frame[i] = (uint8_t)(i * 23 + 9);
    uint16_t crc = freedv_gen_crc16(frame, bytes - 2);
    frame[bytes - 2] = crc >> 8; frame[bytes - 1] = crc & 0xff;

    int16_t *pre = calloc(cap,2), *dat = calloc(cap,2), *post = calloc(cap,2);
    int np = be->preamble_tx(ctx, pre);
    int nd = be->rawdata_tx(ctx, dat, frame);
    int ns = be->postamble_tx(ctx, post);
    int blen = np + nd + ns;

    /* [burst][idle][burst][idle] — the second must decode too. */
    int idle  = 400 * nin;               /* 16 s, comfortably wraps the window */
    int total = blen + idle + blen + idle;
    int16_t *pb = calloc((size_t)total, 2);
    int p = 0;
    for (int rep = 0; rep < 2; rep++)
    {
        memcpy(pb + p, pre,  (size_t)np * 2); p += np;
        memcpy(pb + p, dat,  (size_t)nd * 2); p += nd;
        memcpy(pb + p, post, (size_t)ns * 2); p += ns;
        for (int i = 0; i < idle; i++) pb[p + i] = (int16_t)(coin() ? 9 : -9);
        p += idle;
    }

    /* Count how many of the two bursts decode. */
    int chunk = 880, held = 0, decodes = 0;
    int16_t *acc = calloc((size_t)chunk + nin, 2);
    uint8_t *out = calloc((size_t)bytes, 1);
    for (int off = 0; off + chunk <= total; off += chunk)
    {
        memcpy(acc + held, &pb[off], (size_t)chunk * 2);
        held += chunk;
        while (held >= nin)
        {
            if (be->rawdata_rx(ctx, out, acc) > 0) decodes++;
            held -= nin;
            if (held > 0) memmove(acc, acc + nin, (size_t)held * 2);
        }
    }
    printf("  bursts decoded: %d of 2\n", decodes);
    free(acc); free(out); free(frame); free(pre); free(dat); free(post); free(pb);

    TEST_ASSERT_EQUAL_INT_MESSAGE(2, decodes,
        "a burst after the RX window wrapped did not decode");
}

void test_mfsk_modem_decodes_burst_behind_a_failed_anchor(void)
{
    /* A located preamble whose payload is resident but fails CRC must NOT stay
     * cached as the anchor.  The decoder keeps the anchor to avoid re-running
     * the correlation over the whole window, so settling on a dead one blinds it
     * until that anchor slides out -- long enough, with a two-burst window, to
     * lose the real burst sitting behind it.  This matters more the lower the
     * accept threshold goes, since weak-signal detection admits more bad
     * anchors by construction.
     *
     * Neither burst carries a postamble: the postamble fallback is a second,
     * full-window correlation that would otherwise mask the defect here, and on
     * a real half-duplex link the burst tail is not guaranteed either. */
    int bytes = be->bits_per_frame(ctx) / 8;
    int nin   = be->nin(ctx);
    int cap   = be->n_tx_samples(ctx) + 40000;

    uint8_t *frame = malloc(bytes);
    for (int i = 0; i < bytes - 2; i++) frame[i] = (uint8_t)(i * 17 + 5);
    uint16_t crc = freedv_gen_crc16(frame, bytes - 2);
    frame[bytes - 2] = crc >> 8; frame[bytes - 1] = crc & 0xff;

    int16_t *pre = calloc(cap,2), *dat = calloc(cap,2);
    int np = be->preamble_tx(ctx, pre);
    int nd = be->rawdata_tx(ctx, dat, frame);

    int gap   = 4 * nin;
    int trail = 12 * nin;                 /* room for the real payload to become resident */
    int total = (np + nd) * 2 + gap + trail;
    int16_t *pb = calloc((size_t)total, 2);
    int p = 0;

    /* decoy: a genuine preamble with garbage where the payload belongs */
    memcpy(pb + p, pre, (size_t)np * 2); p += np;
    for (int i = 0; i < nd; i++) pb[p + i] = (int16_t)(coin() ? 2200 : -2200);
    p += nd;
    for (int i = 0; i < gap; i++) pb[p + i] = (int16_t)(coin() ? 9 : -9);
    p += gap;

    /* the real burst, close enough behind that the decoy anchor is still in view */
    memcpy(pb + p, pre, (size_t)np * 2); p += np;
    memcpy(pb + p, dat, (size_t)nd * 2); p += nd;
    for (int i = 0; i < trail; i++) pb[p + i] = (int16_t)(coin() ? 9 : -9);

    int chunk = 880, held = 0, match = 0;
    int16_t *acc = calloc((size_t)chunk + nin, 2);
    uint8_t *out = calloc((size_t)bytes, 1);
    for (int off = 0; off + chunk <= total; off += chunk)
    {
        memcpy(acc + held, &pb[off], (size_t)chunk * 2);
        held += chunk;
        while (held >= nin)
        {
            if (be->rawdata_rx(ctx, out, acc) > 0 &&
                memcmp(out, frame, (size_t)bytes) == 0) match++;
            held -= nin;
            if (held > 0) memmove(acc, acc + nin, (size_t)held * 2);
        }
    }
    printf("  payload-match=%d\n", match);
    free(acc); free(out); free(frame); free(pre); free(dat); free(pb);

    TEST_ASSERT_EQUAL_INT_MESSAGE(1, match,
        "burst behind a failed anchor was lost -- is the dead anchor still cached?");
}

/* True single-sideband frequency shift of a real passband signal: form the
 * analytic signal with a Hilbert FIR, rotate, take the real part. Multiplying
 * by a cosine would make two sidebands, which is not what a mistuned radio
 * does.  The loop below correlates with h rather than convolving, so q is
 * MINUS the Hilbert transform -- hence + q sin: with - q sin, as it was, every
 * shift went the other way (a 1000 Hz tone moved "+16 Hz" came out at 984 Hz),
 * which no decode noticed but the reported offset does. */
static void shift_hz(int16_t *x, int n, double df, double fs)
{
    enum { HT = 101 };
    double h[HT];
    for (int i = 0; i < HT; i++) {
        int k = i - HT / 2;
        if (k == 0 || (k % 2) == 0) { h[i] = 0.0; continue; }
        double w = 0.54 - 0.46 * cos(2.0 * M_PI * i / (HT - 1));
        h[i] = (2.0 / (M_PI * k)) * w;
    }
    double *q = calloc((size_t)n, sizeof(double));
    for (int i = 0; i < n; i++) {
        double acc = 0.0;
        for (int j = 0; j < HT; j++) {
            int idx = i - HT / 2 + j;
            if (idx >= 0 && idx < n) acc += h[j] * (double)x[idx];
        }
        q[i] = acc;
    }
    for (int i = 0; i < n; i++) {
        double ph = 2.0 * M_PI * df * (double)i / fs;
        double v  = (double)x[i] * cos(ph) + q[i] * sin(ph);
        if (v >  32767.0) v =  32767.0;
        if (v < -32768.0) v = -32768.0;
        x[i] = (int16_t)lrint(v);
    }
    free(q);
}

void test_mfsk_modem_decodes_with_dial_offset(void)
{
    /* A mistuned radio shifts every tone. Beyond half a subcarrier (15.6 Hz
     * here) the nominal FFT bins see nothing and the mode goes deaf: measured
     * on the pre-fix decoder, 12 Hz decoded 10/10 and 16 Hz decoded 0/10.
     * Acquisition therefore has to search frequency as well as time.
     *
     * 47 Hz is deliberately 1.5 subcarriers -- an offset that defeats both the
     * original decoder AND a whole-bin-only hypothesis grid, since it sits
     * exactly between two whole-bin hypotheses. */
    const double offsets[] = { 0.0, 16.0, 47.0, 94.0 };

    for (unsigned oi = 0; oi < sizeof(offsets)/sizeof(offsets[0]); oi++)
    {
        be->close(ctx);
        ctx = be->open(MERCURY_MODE_MFSK);
        TEST_ASSERT_NOT_NULL(ctx);
        if (be->configure) be->configure(ctx, 1, 0);

        int bytes = be->bits_per_frame(ctx) / 8;
        int nin   = be->nin(ctx);
        int cap   = be->n_tx_samples(ctx) + 40000;

        uint8_t *frame = malloc(bytes);
        for (int i = 0; i < bytes - 2; i++) frame[i] = (uint8_t)(i * 31 + 7);
        uint16_t crc = freedv_gen_crc16(frame, bytes - 2);
        frame[bytes - 2] = crc >> 8; frame[bytes - 1] = crc & 0xff;

        int16_t *pre = calloc(cap,2), *dat = calloc(cap,2), *post = calloc(cap,2);
        int np = be->preamble_tx(ctx, pre);
        int nd = be->rawdata_tx(ctx, dat, frame);
        int ns = be->postamble_tx(ctx, post);

        int lead = 2 * nin, trail = 8 * nin;
        int total = lead + np + nd + ns + trail;
        int16_t *pb = calloc((size_t)total, 2);
        int p = lead;
        memcpy(pb + p, pre,  (size_t)np * 2); p += np;
        memcpy(pb + p, dat,  (size_t)nd * 2); p += nd;
        memcpy(pb + p, post, (size_t)ns * 2);

        if (offsets[oi] != 0.0) shift_hz(pb, total, offsets[oi], 8000.0);

        int chunk = 880, held = 0, match = 0;
        int16_t *acc = calloc((size_t)chunk + nin, 2);
        uint8_t *out = calloc((size_t)bytes, 1);
        for (int off = 0; off + chunk <= total; off += chunk) {
            memcpy(acc + held, &pb[off], (size_t)chunk * 2);
            held += chunk;
            while (held >= nin) {
                if (be->rawdata_rx(ctx, out, acc) > 0 &&
                    memcmp(out, frame, (size_t)bytes) == 0) match++;
                held -= nin;
                if (held > 0) memmove(acc, acc + nin, (size_t)held * 2);
            }
        }
        float foff = 0.0f;
        int have = be->get_freq_offset(ctx, &foff);
        printf("  dial offset %+6.1f Hz (%.2f bins): %s, reported %+.1f Hz\n", offsets[oi],
               offsets[oi] / (8000.0 / 256.0), match ? "decoded" : "LOST", (double)foff);
        free(acc); free(out); free(frame); free(pre); free(dat); free(post); free(pb);

        char msg[96];
        snprintf(msg, sizeof msg, "burst lost at a %.0f Hz dial offset", offsets[oi]);
        TEST_ASSERT_TRUE_MESSAGE(match >= 1, msg);
        /* What the operator is shown: to the payload's eighth of a
         * subcarrier (3.9 Hz), with the sign of the shift. */
        TEST_ASSERT_TRUE(have);
        TEST_ASSERT_FLOAT_WITHIN(4.0f, (float)offsets[oi], foff);
    }
}

/* A receiver whose sound card runs `ratio` times fast: band-limited
 * resampling, a Blackman-windowed sinc 32 taps either side. */
static int16_t *resample_clock(const int16_t *x, int n, double ratio, int *m_out)
{
    enum { HALF = 32 };
    int m = (int)floor((double)n * ratio);
    int16_t *y = calloc((size_t)m, sizeof(int16_t));
    for (int i = 0; i < m; i++) {
        double t = (double)i / ratio, a = 0.0;
        int c = (int)floor(t);
        for (int j = c - HALF + 1; j <= c + HALF; j++) {
            if (j < 0 || j >= n) continue;
            double d = t - (double)j, w = M_PI * (d / HALF + 1.0);
            double v = d == 0.0 ? 1.0 : sin(M_PI * d) / (M_PI * d);
            a += x[j] * v * (0.42 - 0.5 * cos(w) + 0.08 * cos(2.0 * w));
        }
        y[i] = (int16_t)lrint(a > 32767 ? 32767 : a < -32768 ? -32768 : a);
    }
    *m_out = m;
    return y;
}

/* A sample-clock error walks the symbols out from under a decoder that reads
 * them at the nominal spacing: the old one held only +/-0.2 %, and a capture
 * through a rate converter that ran 1.5 % slow decoded no MFSK frame at all.
 * The payload is read at a searched sample ratio; the offset reported is the
 * one the clock moves 1500 Hz by, 1500 (1/ratio - 1). */
void test_mfsk_modem_decodes_with_clock_error(void)
{
    const double ratios[] = { 0.985, 1.015 };
    for (unsigned ri = 0; ri < sizeof(ratios) / sizeof(ratios[0]); ri++)
    {
        be->close(ctx);
        ctx = be->open(MERCURY_MODE_MFSK);
        TEST_ASSERT_NOT_NULL(ctx);

        int bytes = be->bits_per_frame(ctx) / 8;
        int nin   = be->nin(ctx);
        int cap   = be->n_tx_samples(ctx) + 40000;
        uint8_t *frame = malloc(bytes);
        for (int i = 0; i < bytes - 2; i++) frame[i] = (uint8_t)(i * 13 + 5);
        uint16_t crc = freedv_gen_crc16(frame, bytes - 2);
        frame[bytes - 2] = crc >> 8; frame[bytes - 1] = crc & 0xff;

        int16_t *pre = calloc(cap, 2), *dat = calloc(cap, 2), *post = calloc(cap, 2);
        int np = be->preamble_tx(ctx, pre);
        int nd = be->rawdata_tx(ctx, dat, frame);
        int ns = be->postamble_tx(ctx, post);
        int lead = 2 * nin, trail = 16 * nin;
        int total = lead + np + nd + ns + trail;
        int16_t *pb = calloc((size_t)total, 2);
        memcpy(pb + lead, pre, (size_t)np * 2);
        memcpy(pb + lead + np, dat, (size_t)nd * 2);
        memcpy(pb + lead + np + nd, post, (size_t)ns * 2);

        int m = 0;
        int16_t *rx = resample_clock(pb, total, ratios[ri], &m);
        uint8_t *out = calloc((size_t)bytes, 1);
        int n = feed_and_decode(rx, m, out);
        float foff = 0.0f;
        int have = be->get_freq_offset(ctx, &foff);
        double want = MFSK_CENTRE_HZ * (1.0 / ratios[ri] - 1.0);
        printf("  clock x%.3f: %s, reported %+.1f Hz (expected %+.1f)\n", ratios[ri],
               n == bytes ? "decoded" : "LOST", (double)foff, want);

        char msg[64];
        snprintf(msg, sizeof msg, "burst lost at clock ratio %.3f", ratios[ri]);
        TEST_ASSERT_EQUAL_INT_MESSAGE(bytes, n, msg);
        TEST_ASSERT_EQUAL_MEMORY(frame, out, bytes);
        TEST_ASSERT_TRUE(have);
        TEST_ASSERT_FLOAT_WITHIN(4.0f, (float)want, foff);
        free(frame); free(pre); free(dat); free(post); free(pb); free(rx); free(out);
    }
}

/* A gap in the transmitter's audio: its playback ran dry and silence went
 * into the burst, so everything after it arrives late (on air: 25 ms, 200
 * samples, 4.5 s into a floor frame, lost at 18 dB SNR), or a network audio
 * path lost a packet and everything after it arrives early.  The preamble
 * places the symbols before the gap and the postamble those after it, and
 * the payload is read with a switch between the two.  Three kinds: the
 * on-air one; silence of nearly a whole symbol (320 samples), where both
 * placements line windows up with symbols and only the silence shows where
 * the gap is; and samples lost, about a whole symbol of them, with no
 * silence to show it. */
void test_mfsk_modem_decodes_burst_with_a_playback_gap(void)
{
    const struct { double at; int n; } gaps[] = { { 0.35, 200 }, { 0.5, 300 }, { 0.6, -340 } };
    for (unsigned gi = 0; gi < sizeof(gaps) / sizeof(gaps[0]); gi++)
    {
        be->close(ctx);
        ctx = be->open(MERCURY_MODE_MFSK);
        TEST_ASSERT_NOT_NULL(ctx);

        int bytes = be->bits_per_frame(ctx) / 8;
        int nin   = be->nin(ctx);
        int cap   = be->n_tx_samples(ctx) + 40000;
        uint8_t *frame = malloc(bytes);
        for (int i = 0; i < bytes - 2; i++) frame[i] = (uint8_t)(i * 29 + 3);
        uint16_t crc = freedv_gen_crc16(frame, bytes - 2);
        frame[bytes - 2] = crc >> 8; frame[bytes - 1] = crc & 0xff;

        int16_t *pre = calloc(cap, 2), *dat = calloc(cap, 2), *post = calloc(cap, 2);
        int np = be->preamble_tx(ctx, pre);
        int nd = be->rawdata_tx(ctx, dat, frame);
        int ns = be->postamble_tx(ctx, post);
        int lead = 2 * nin, trail = 16 * nin;
        int len = lead + np + nd + ns + trail;
        int16_t *burst = calloc((size_t)len, 2);
        memcpy(burst + lead, pre, (size_t)np * 2);
        memcpy(burst + lead + np, dat, (size_t)nd * 2);
        memcpy(burst + lead + np + nd, post, (size_t)ns * 2);

        /* The gap, inside the payload: n samples of silence in, or -n out. */
        int at = lead + np + (int)(gaps[gi].at * nd), n = gaps[gi].n;
        int total = len + n;
        int16_t *pb = calloc((size_t)total, 2);
        memcpy(pb, burst, (size_t)at * 2);
        if (n > 0)
            memcpy(pb + at + n, burst + at, (size_t)(len - at) * 2);
        else
            memcpy(pb + at, burst + at - n, (size_t)(len - at + n) * 2);

        uint8_t *out = calloc((size_t)bytes, 1);
        int got = feed_and_decode(pb, total, out);
        printf("  gap of %+d samples at %.0f %% of the payload: %s\n", n, 100.0 * gaps[gi].at,
               got == bytes ? "decoded" : "LOST");
        char msg[80];
        snprintf(msg, sizeof msg, "burst lost with a gap of %+d samples", n);
        TEST_ASSERT_EQUAL_INT_MESSAGE(bytes, got, msg);
        TEST_ASSERT_EQUAL_MEMORY(frame, out, bytes);
        free(frame); free(pre); free(dat); free(post); free(burst); free(pb); free(out);
    }
}

/* The bandwidth the backend reports is what the UI shows the operator, so it
 * has to describe the signal that actually goes on the air -- not just restate
 * the constant it was computed from.  Transmit a data burst, measure where its
 * energy really sits, and require the reported figure to match.
 *
 * The spectrum must be averaged over the WHOLE burst: MFSK lights one tone of
 * the 32 per symbol, so any single short window sees only the handful of tones
 * that symbol happened to use (a 4096-sample window spans 12.8 symbols and
 * measures ~690 Hz).  Only across the full burst does the modulation visit the
 * whole grid it occupies. */
/* Every MFSK geometry, not only the floor's: the 1 kHz floor (100), the
 * 500 Hz floor (103) and the 2 kHz rung (104) each have their own carrier
 * table, tone spacing and frequency search.  For each: a round trip at
 * offsets of 0, half a tone, 1.5 tones (between two whole-bin hypotheses)
 * and the edge of the +/-94 Hz dial search, the offset it reports, its
 * reported bandwidth against the spectrum it emits, centred on 1500 Hz, and
 * no clipping.  A carrier table whose phase is not continuous over its
 * period, or a search scaled wrongly for the spacing, fails here. */
static int decode_at_offset(int mode, double offset_hz, float *foff_out)
{
    void *c = be->open(mode);
    TEST_ASSERT_NOT_NULL(c);
    if (be->configure) be->configure(c, 1, 0);
    int bytes = be->bits_per_frame(c) / 8, nin = be->nin(c), cap = be->n_tx_samples(c) + 40000;
    uint8_t *frame = malloc((size_t)bytes);
    for (int i = 0; i < bytes - 2; i++) frame[i] = (uint8_t)(i * 23 + mode);
    uint16_t crc = freedv_gen_crc16(frame, bytes - 2);
    frame[bytes - 2] = crc >> 8; frame[bytes - 1] = crc & 0xff;
    int16_t *pre = calloc((size_t)cap, 2), *dat = calloc((size_t)cap, 2), *post = calloc((size_t)cap, 2);
    int np = be->preamble_tx(c, pre), nd = be->rawdata_tx(c, dat, frame), ns = be->postamble_tx(c, post);
    int lead = 2 * nin, trail = 8 * nin, total = lead + np + nd + ns + trail;
    int16_t *pb = calloc((size_t)total, 2);
    memcpy(pb + lead, pre, (size_t)np * 2);
    memcpy(pb + lead + np, dat, (size_t)nd * 2);
    memcpy(pb + lead + np + nd, post, (size_t)ns * 2);
    if (offset_hz != 0.0) shift_hz(pb, total, offset_hz, 8000.0);
    int match = 0, held = 0, chunk = 880;
    int16_t *acc = calloc((size_t)chunk + (size_t)nin, 2);
    uint8_t *out = calloc((size_t)bytes, 1);
    for (int off = 0; off + chunk <= total && !match; off += chunk) {
        memcpy(acc + held, &pb[off], (size_t)chunk * 2);
        held += chunk;
        while (held >= nin) {
            if (be->rawdata_rx(c, out, acc) > 0 && memcmp(out, frame, (size_t)bytes) == 0) match = 1;
            held -= nin;
            if (held > 0) memmove(acc, acc + nin, (size_t)held * 2);
        }
    }
    float f = 0.0f;
    if (!be->get_freq_offset(c, &f)) f = NAN;
    *foff_out = f;
    free(acc); free(out); free(frame); free(pre); free(dat); free(post); free(pb);
    be->close(c);
    return match;
}

/* The pattern detector looks for the peer's ACK and BREAK where its MFSK
 * frames were measured (mfsk_pattern_set_rx_offset), with the offset the frame
 * decoder reports, as modem.c passes it on.  On air (N3JXB and KG9NI,
 * 2026-11-23) the stations were ~100 Hz apart: frames decoded, and no pattern
 * was heard either way, the detector being centred on nominal.  A frame and a
 * pattern sent at the same offset: centred, the pattern is missed; at the
 * frame's measured offset, it is heard.  Either side of nominal. */
static int pattern_heard_at(double df, float rx_off)
{
    const int burst = mfsk_pattern_max_tx_samples();
    int total = 4 * burst;
    int16_t *pb = calloc((size_t)total, sizeof(int16_t));
    int n = mfsk_pattern_tx(pb + burst, 0);
    TEST_ASSERT_TRUE(n > 0);
    shift_hz(pb, total, df, 8000.0);
    mfsk_pattern_set_rx_offset(rx_off);
    mfsk_pattern_window_t w = {0};
    int hit = 0, isb = 0;
    for (int off = 0; off + 160 <= total && !hit; off += 160)
        hit = mfsk_pattern_window_push(&w, pb + off, 160, &isb);
    mfsk_pattern_window_free(&w);
    mfsk_pattern_set_rx_offset(0.0f);
    free(pb);
    return hit && !isb;
}

void test_mfsk_pattern_heard_at_the_offset_its_frames_measured(void)
{
    static const double DF[] = { 105.0, -105.0 };
    for (unsigned i = 0; i < sizeof DF / sizeof DF[0]; i++) {
        float foff = 0.0f;
        char msg[96];
        snprintf(msg, sizeof msg, "frame lost %+.0f Hz off", DF[i]);
        TEST_ASSERT_TRUE_MESSAGE(decode_at_offset(MERCURY_MODE_MFSK, DF[i], &foff), msg);
        snprintf(msg, sizeof msg, "pattern %+.0f Hz off heard centred", DF[i]);
        TEST_ASSERT_FALSE_MESSAGE(pattern_heard_at(DF[i], 0.0f), msg);
        snprintf(msg, sizeof msg, "pattern %+.0f Hz off missed at the measured %+.1f Hz", DF[i], (double)foff);
        TEST_ASSERT_TRUE_MESSAGE(pattern_heard_at(DF[i], foff), msg);
    }
}

/* The same at the session's other MFSK geometries, which modem.c takes the
 * offset from too: a frame on the 2 kHz MFSK (MFSK_W2, rung 1 of BW2300 and
 * BW2750), whose session's patterns are the floor's; and one on the 500 Hz
 * MFSK (MFSK_N32, the floor of BW500 and the deep floor of a wider session),
 * whose patterns are the narrow geometry's.  There, centred, the pattern
 * search (+/-2.5 bins of 15.625 Hz) held to ~45 Hz where the frames decode to
 * ~100: a BW500 link 50 Hz off already lost every pattern.  Each case is off
 * by more than its centred pattern range (#661 review). */
void test_mfsk_pattern_heard_at_the_offset_every_geometry_measured(void)
{
    static const struct { int frame, geom; double df; } C[] = {
        { MERCURY_MODE_MFSK_W2,  MERCURY_MODE_MFSK,     100.0 },
        { MERCURY_MODE_MFSK_W2,  MERCURY_MODE_MFSK,     -95.0 },
        { MERCURY_MODE_MFSK_N32, MERCURY_MODE_MFSK_N32,  60.0 },
        { MERCURY_MODE_MFSK_N32, MERCURY_MODE_MFSK_N32, -60.0 },
        { MERCURY_MODE_MFSK_N32, MERCURY_MODE_MFSK_N32,  95.0 },
    };
    for (unsigned i = 0; i < sizeof C / sizeof C[0]; i++) {
        char msg[128];
        float foff = 0.0f;
        mfsk_pattern_set_geometry(C[i].geom);
        snprintf(msg, sizeof msg, "mode %d frame lost %+.0f Hz off", C[i].frame, C[i].df);
        TEST_ASSERT_TRUE_MESSAGE(decode_at_offset(C[i].frame, C[i].df, &foff), msg);
        snprintf(msg, sizeof msg, "mode %d: pattern %+.0f Hz off heard centred", C[i].geom, C[i].df);
        TEST_ASSERT_FALSE_MESSAGE(pattern_heard_at(C[i].df, 0.0f), msg);
        snprintf(msg, sizeof msg, "mode %d: pattern %+.0f Hz off missed at the measured %+.1f Hz",
                 C[i].geom, C[i].df, (double)foff);
        TEST_ASSERT_TRUE_MESSAGE(pattern_heard_at(C[i].df, foff), msg);
    }
    mfsk_pattern_set_geometry(MERCURY_MODE_MFSK);
}

void test_mfsk_modem_every_geometry(void)
{
    const struct { int mode; double tone_hz; int bw_hz; } g[] = {
        { MERCURY_MODE_MFSK, 31.25, 1000 }, { MERCURY_MODE_MFSK_N32, 15.625, 500 }, { MERCURY_MODE_MFSK_W2, 62.5, 2000 },
        { MERCURY_MODE_MFSK_SC, 31.25, 1000 },      /* the short connect frames: */
        { MERCURY_MODE_MFSK_N32_SC, 15.625, 500 },  /* their floors' geometries */
    };
    for (unsigned gi = 0; gi < sizeof g / sizeof g[0]; gi++) {
        const double offs[] = { 0.0, 0.5 * g[gi].tone_hz, 1.5 * g[gi].tone_hz, 94.0 };
        for (unsigned oi = 0; oi < sizeof offs / sizeof offs[0]; oi++) {
            float foff = 0.0f;
            int ok = decode_at_offset(g[gi].mode, offs[oi], &foff);
            char msg[128];
            snprintf(msg, sizeof msg, "mode %d: burst lost at a %.1f Hz dial offset", g[gi].mode, offs[oi]);
            TEST_ASSERT_TRUE_MESSAGE(ok, msg);
            /* to an eighth of a tone, as the floor's test asks */
            snprintf(msg, sizeof msg, "mode %d: offset %.1f Hz reported as %.1f", g[gi].mode, offs[oi], (double)foff);
            TEST_ASSERT_FLOAT_WITHIN_MESSAGE((float)(g[gi].tone_hz / 8.0 + 0.5), (float)offs[oi], foff, msg);
        }
        /* reported bandwidth, centre and no clipping, on the emitted burst */
        void *c = be->open(g[gi].mode);
        TEST_ASSERT_NOT_NULL(c);
        TEST_ASSERT_EQUAL_INT(g[gi].bw_hz, be->bandwidth_hz(c));
        int bytes = be->bits_per_frame(c) / 8;
        uint8_t *frame = calloc((size_t)bytes, 1);
        for (int i = 0; i < bytes; i++) frame[i] = (uint8_t)(i * 7 + 1);
        int16_t *dat = calloc((size_t)be->n_tx_samples(c) + 40000, 2);
        int nd = be->rawdata_tx(c, dat, frame);
        int peak = 0;
        for (int i = 0; i < nd; i++) if (abs(dat[i]) > peak) peak = abs(dat[i]);
        TEST_ASSERT_TRUE_MESSAGE(peak <= 16384, "MFSK TX peak leaves no headroom for the operator's TX gain");
        const int N = 512, hop = 256;
        double *psd = calloc((size_t)N / 2, sizeof(double)), total = 0.0;
        for (int off = 0; off + N <= nd; off += hop)
            for (int k = 0; k < N / 2; k++) {
                double re = 0, im = 0;
                for (int n = 0; n < N; n++) {
                    double w = 0.5 - 0.5 * cos(2.0 * M_PI * n / (N - 1)), a = 2.0 * M_PI * k * n / N;
                    re += w * dat[off + n] * cos(a); im -= w * dat[off + n] * sin(a);
                }
                psd[k] += re * re + im * im;
            }
        for (int k = 0; k < N / 2; k++) total += psd[k];
        double acc = 0; int lo = 0, hi = N / 2 - 1;
        for (int k = 0; k < N / 2; k++) { acc += psd[k]; if (acc >= 0.005 * total) { lo = k; break; } }
        acc = 0;
        for (int k = N / 2 - 1; k >= 0; k--) { acc += psd[k]; if (acc >= 0.005 * total) { hi = k; break; } }
        double bin = 8000.0 / N, occ = (hi - lo + 1) * bin, centre = (hi + lo) / 2.0 * bin;
        char msg[160];
        snprintf(msg, sizeof msg, "mode %d: reported %d Hz, occupies %.0f Hz centred on %.0f",
                 g[gi].mode, g[gi].bw_hz, occ, centre);
        TEST_ASSERT_TRUE_MESSAGE(fabs(occ - g[gi].bw_hz) <= 0.15 * g[gi].bw_hz + 2 * bin, msg);
        TEST_ASSERT_TRUE_MESSAGE(fabs(centre - MFSK_CENTRE_HZ) <= 20.0, msg);
        free(psd); free(dat); free(frame);
        be->close(c);
    }
}

/* One burst of a mode (preamble, frame, postamble) appended at *at, after a
 * gap of silence; the frame is CRC-valid and drawn from seed. */
static void put_burst(void *c, int seed, int16_t *pb, int *at, uint8_t *frame_out)
{
    int bytes = be->bits_per_frame(c) / 8;
    for (int i = 0; i < bytes - 2; i++) frame_out[i] = (uint8_t)(i * 13 + seed * 31 + 7);
    uint16_t crc = freedv_gen_crc16(frame_out, bytes - 2);
    frame_out[bytes - 2] = crc >> 8; frame_out[bytes - 1] = crc & 0xff;
    *at += 1600;
    *at += be->preamble_tx(c, pb + *at);
    *at += be->rawdata_tx(c, pb + *at, frame_out);
    *at += be->postamble_tx(c, pb + *at);
}

static int decode_all_with(void *c, int16_t *pb, int total, uint8_t *out)
{
    int nin = be->nin(c);
    for (int off = 0; off + nin <= total; off += nin)
    {
        int n = be->rawdata_rx(c, out, &pb[off]);
        if (n > 0) return n;
    }
    return 0;
}

/* The short connect frames (MERCURY_MODE_MFSK_SC, _N32_SC) carry a CALL or an
 * ACCEPT and its CRC, 16 bytes, in under half the floor's airtime, and share
 * the floor's preamble: a floor decoder still decodes a floor burst right
 * behind a short one, and a short decoder a short burst behind a floor one. */
void test_mfsk_modem_short_connect_frames(void)
{
    const int pairs[2][2] = { { MERCURY_MODE_MFSK, MERCURY_MODE_MFSK_SC },
                              { MERCURY_MODE_MFSK_N32, MERCURY_MODE_MFSK_N32_SC } };
    for (int k = 0; k < 2; k++) {
        void *fl = be->open(pairs[k][0]), *sc = be->open(pairs[k][1]);
        TEST_ASSERT_NOT_NULL(fl); TEST_ASSERT_NOT_NULL(sc);
        TEST_ASSERT_EQUAL_INT(16, be->bits_per_frame(sc) / 8);
        TEST_ASSERT_TRUE(be->n_tx_samples(sc) < 0.45 * be->n_tx_samples(fl));
        TEST_ASSERT_EQUAL_INT(be->bandwidth_hz(fl), be->bandwidth_hz(sc));
        int cap = 3 * (be->n_tx_samples(fl) + be->n_tx_samples(sc)) + 80000;
        int16_t *pb = calloc((size_t)cap, 2);
        uint8_t fa[128], fb[128], out[128];
        for (int order = 0; order < 2; order++) {
            memset(pb, 0, (size_t)cap * 2);
            int at = 0;
            void *first = order == 0 ? sc : fl, *second = order == 0 ? fl : sc;
            put_burst(first, 1 + order, pb, &at, fa);
            put_burst(second, 3 + order, pb, &at, fb);
            at += 8000;
            /* the second burst's own decoder, fresh, over both */
            void *rx = be->open(be->get_mode(second));
            int n = decode_all_with(rx, pb, at, out);
            char msg[96];
            snprintf(msg, sizeof msg, "mode %d lost its burst behind mode %d's",
                     be->get_mode(second), be->get_mode(first));
            TEST_ASSERT_EQUAL_INT_MESSAGE(be->bits_per_frame(second) / 8, n, msg);
            TEST_ASSERT_EQUAL_MEMORY(fb, out, (size_t)n);
            be->close(rx);
        }
        free(pb);
        be->close(fl); be->close(sc);
    }
}

void test_mfsk_modem_reported_bandwidth_matches_emitted_spectrum(void)
{
    TEST_ASSERT_NOT_NULL_MESSAGE(be->bandwidth_hz,
        "MFSK backend reports no bandwidth: the UI would show nothing");
    int reported = be->bandwidth_hz(ctx);

    int bytes = be->bits_per_frame(ctx) / 8;
    uint8_t *frame = malloc(bytes);
    for (int i = 0; i < bytes - 2; i++) frame[i] = (uint8_t)(i * 29 + 3);
    uint16_t crc = freedv_gen_crc16(frame, bytes - 2);
    frame[bytes - 2] = crc >> 8; frame[bytes - 1] = crc & 0xff;

    int16_t *dat = calloc(be->n_tx_samples(ctx) + 40000, 2);
    int nd = be->rawdata_tx(ctx, dat, frame);
    TEST_ASSERT_TRUE(nd > 0);

    /* Welch: 512-point windows (15.6 Hz/bin, resolving the 31.25 Hz grid),
     * hopped by half a window across the entire burst and averaged. */
    const int N = 512, hop = N / 2, fs = be->sample_rate(ctx);
    TEST_ASSERT_TRUE(nd >= N);
    double *psd = calloc(N / 2, sizeof(double));
    int windows = 0;
    for (int off = 0; off + N <= nd; off += hop, windows++)
        for (int k = 0; k < N / 2; k++)
        {
            double re = 0, im = 0;
            for (int n = 0; n < N; n++)
            {
                double w = 0.5 - 0.5 * cos(2.0 * M_PI * n / (N - 1));
                double a = 2.0 * M_PI * k * n / N;
                re += w * dat[off + n] * cos(a);
                im -= w * dat[off + n] * sin(a);
            }
            psd[k] += re * re + im * im;
        }
    TEST_ASSERT_TRUE_MESSAGE(windows > 32, "burst too short to average a spectrum");

    double total = 0;
    for (int k = 0; k < N / 2; k++) total += psd[k];
    TEST_ASSERT_TRUE(total > 0);

    /* Trim 0.5% of the energy off each end: the occupied band. */
    double acc = 0; int lo = 0, hi = N / 2 - 1;
    for (int k = 0; k < N / 2; k++) { acc += psd[k]; if (acc >= 0.005 * total) { lo = k; break; } }
    acc = 0;
    for (int k = N / 2 - 1; k >= 0; k--) { acc += psd[k]; if (acc >= 0.005 * total) { hi = k; break; } }

    double bin_hz    = (double)fs / N;
    double occupied  = (hi - lo + 1) * bin_hz;
    double centre_hz = (hi + lo) / 2.0 * bin_hz;

    char msg[192];
    snprintf(msg, sizeof msg,
             "reported %d Hz but the burst occupies %.0f Hz (%.0f-%.0f Hz, centre %.0f)",
             reported, occupied, lo * bin_hz, hi * bin_hz, centre_hz);
    /* 15%: the reported figure counts lit subcarriers x spacing, while the
     * measurement also catches each subcarrier's own skirt. */
    TEST_ASSERT_TRUE_MESSAGE(fabs(occupied - reported) <= 0.15 * reported, msg);

    /* And it has to fit where an SSB radio can pass it. */
    TEST_ASSERT_TRUE_MESSAGE(reported > 0 && reported <= 2400,
        "MFSK occupies more than an SSB passband");
    /* Centred on 1500 Hz, like the codec2 modes, so one passband setting
     * suits every rung.  Through 1.9.18 it sat around 2016 Hz (tones
     * 1531..2500 Hz), which operators read, rightly, as off-centre. */
    TEST_ASSERT_TRUE_MESSAGE(fabs(centre_hz - MFSK_CENTRE_HZ) <= 20.0, msg);

    free(psd); free(dat); free(frame);
}

void test_mfsk_modem_tx_does_not_clip(void)
{
    int bytes = be->bits_per_frame(ctx) / 8;
    int cap   = be->n_tx_samples(ctx) + 40000;

    uint8_t *frame = malloc(bytes);
    for (int i = 0; i < bytes - 2; i++) frame[i] = (uint8_t)(i * 13 + 7);
    uint16_t crc = freedv_gen_crc16(frame, bytes - 2);
    frame[bytes - 2] = crc >> 8; frame[bytes - 1] = crc & 0xff;

    int16_t *pre = calloc(cap, 2), *dat = calloc(cap, 2), *post = calloc(cap, 2);
    int np = be->preamble_tx(ctx, pre);
    int nd = be->rawdata_tx(ctx, dat, frame);
    int ns = be->postamble_tx(ctx, post);

    const int16_t *parts[3] = { pre, dat, post };
    const int      lens[3]  = { np,  nd,  ns  };
    for (int p = 0; p < 3; p++)
    {
        long clipped = 0;
        int  peak = 0;
        for (int i = 0; i < lens[p]; i++)
        {
            int v = abs(parts[p][i]);
            if (v > peak) peak = v;
            if (v >= 32700) clipped++;
        }
        TEST_ASSERT_EQUAL_INT_MESSAGE(0, (int)clipped,
            "MFSK TX clipped its own samples: lower MFSK_TXAMP");
        /* >=6 dB of headroom so a +6 dB operator gain still fits. */
        TEST_ASSERT_TRUE_MESSAGE(peak <= 16384,
            "MFSK TX peak leaves no headroom for the operator's TX gain");
    }
    free(frame); free(pre); free(dat); free(post);
}

void test_mfsk_modem_noise_no_false_decode(void)
{
    int bytes = be->bits_per_frame(ctx) / 8;
    int total = be->n_tx_samples(ctx) + 8000;
    int16_t *pb = malloc((size_t)total * 2);
    for (int i = 0; i < total; i++) pb[i] = (int16_t)((coin() ? 1 : -1) * (400 + (int)(s_rng % 400)));
    uint8_t *out = calloc(bytes, 1);
    int n = feed_and_decode(pb, total, out);
    TEST_ASSERT_EQUAL_INT(0, n);                  /* noise never yields a CRC-valid frame */
    free(pb); free(out);
}

/* A decoder that starts listening partway through a burst -- after its own
 * station's TX, or when the carousel rebinds it to MFSK from another rung --
 * has the tail of that burst at the head of its window, and the tail ends in
 * the postamble: the preamble two tones up, which the dial-offset sweep finds
 * as a perfect preamble.  That anchor fails CRC and is rejected, but the
 * search refined its way back onto it and it sat as "already tried" while the
 * next burst went by: 5 of 9 join points lost the next burst on a clean
 * channel, and on air a frame decoded 13 s late, whose answer keyed over the
 * sender.  Join at points across a burst; the next must decode by its end. */
void test_mfsk_modem_decodes_next_burst_after_joining_midway(void)
{
    int bytes = be->bits_per_frame(ctx) / 8, nin = be->nin(ctx), fs = be->sample_rate(ctx);
    uint8_t *f1 = malloc(bytes), *f2 = malloc(bytes), *out = calloc(bytes, 1);
    for (int i = 0; i < bytes - 2; i++) { f1[i] = (uint8_t)(i * 7 + 3); f2[i] = (uint8_t)(i * 7 + 4); }
    uint16_t c = freedv_gen_crc16(f1, bytes - 2); f1[bytes - 2] = c >> 8; f1[bytes - 1] = c & 0xff;
    c = freedv_gen_crc16(f2, bytes - 2); f2[bytes - 2] = c >> 8; f2[bytes - 1] = c & 0xff;
    int cap = be->n_tx_samples(ctx) * 2 + 40000;
    int16_t *b1 = calloc(cap, 2), *b2 = calloc(cap, 2);
    int n1 = be->preamble_tx(ctx, b1); n1 += be->rawdata_tx(ctx, b1 + n1, f1); n1 += be->postamble_tx(ctx, b1 + n1);
    int n2 = be->preamble_tx(ctx, b2); n2 += be->rawdata_tx(ctx, b2 + n2, f2); n2 += be->postamble_tx(ctx, b2 + n2);
    const double tails[] = { 0.1, 0.2, 0.3, 0.4, 0.5, 0.6, 0.7, 0.8, 0.9 };
    for (size_t ti = 0; ti < sizeof tails / sizeof tails[0]; ti++) {
        be->close(ctx); ctx = be->open(MERCURY_MODE_MFSK);
        int t1 = (int)(n1 * tails[ti]), gap = fs / 10, total = t1 + gap + n2 + 2 * fs;
        int16_t *x = calloc(total, 2);
        memcpy(x, b1 + n1 - t1, (size_t)t1 * 2);
        memcpy(x + t1 + gap, b2, (size_t)n2 * 2);
        int end2 = t1 + gap + n2, got = -1;
        for (int off = 0; off + nin <= total && got < 0; off += nin)
            if (be->rawdata_rx(ctx, out, &x[off]) > 0 && !memcmp(out, f2, bytes)) got = off + nin;
        char msg[96];
        snprintf(msg, sizeof msg, "joined with %.0f%% of a burst left: next burst %s", tails[ti] * 100,
                 got < 0 ? "lost" : "late");
        TEST_ASSERT_TRUE_MESSAGE(got >= 0 && got <= end2 + fs / 2, msg);
        free(x);
    }
    free(b1); free(b2); free(f1); free(f2); free(out);
}

/* Out-of-band emission.  Every symbol used to start with a hard jump in phase
 * and tone, and a rectangular tone's spectrum falls off only as 1/f: the burst
 * measured -27..-34 dB across the whole band against -50..-66 dB for codec2's
 * modes, and was heard on air as spikes all over the spectrum.  Transmit what
 * the radio sends -- a whole burst, and a pattern -- and require everything
 * more than 400 Hz outside the lit band to sit 45 dB under it. */
static double worst_oob_db(const int16_t *x, int n, int fs, double lo_hz, double hi_hz)
{
    const int N = 512, hop = N / 2;
    double psd[256] = {0};
    for (int off = 0; off + N <= n; off += hop)
        for (int k = 0; k < N / 2; k++) {
            double re = 0, im = 0;
            for (int i = 0; i < N; i++) {
                double w = 0.5 - 0.5 * cos(2.0 * M_PI * i / (N - 1));
                double a = 2.0 * M_PI * k * i / N;
                re += w * x[off + i] * cos(a);
                im -= w * x[off + i] * sin(a);
            }
            psd[k] += re * re + im * im;
        }
    double bin = (double)fs / N, in = 0, worst = 0;
    int nin = 0;
    for (int k = 0; k < N / 2; k++)
        if (k * bin >= lo_hz && k * bin <= hi_hz) { in += psd[k]; nin++; }
    in /= nin;
    /* 100 Hz bands, so a single quiet bin cannot pass for a clean band. */
    for (double f = 0; f + 100 <= fs / 2.0; f += 100) {
        if (f + 100 > lo_hz - 400 && f < hi_hz + 400) continue;
        double b = 0; int nb = 0;
        for (int k = 0; k < N / 2; k++)
            if (k * bin >= f && k * bin < f + 100) { b += psd[k]; nb++; }
        if (nb && b / nb > worst) worst = b / nb;
    }
    return 10.0 * log10(worst / in + 1e-30);
}

void test_mfsk_modem_out_of_band_emission(void)
{
    int bytes = be->bits_per_frame(ctx) / 8;
    uint8_t *frame = malloc(bytes);
    for (int i = 0; i < bytes - 2; i++) frame[i] = (uint8_t)(i * 29 + 3);
    uint16_t crc = freedv_gen_crc16(frame, bytes - 2);
    frame[bytes - 2] = crc >> 8; frame[bytes - 1] = crc & 0xff;
    int cap = be->n_tx_samples(ctx) * 2 + 40000;
    int16_t *x = calloc(cap, 2);
    int n = be->preamble_tx(ctx, x);
    n += be->rawdata_tx(ctx, x + n, frame);
    n += be->postamble_tx(ctx, x + n);
    int fs = be->sample_rate(ctx);
    double half = be->bandwidth_hz(ctx) / 2.0;
    char msg[128];
    double burst = worst_oob_db(x, n, fs, MFSK_CENTRE_HZ - half, MFSK_CENTRE_HZ + half);
    snprintf(msg, sizeof msg, "burst: %.1f dB out of band", burst);
    TEST_ASSERT_TRUE_MESSAGE(burst <= -45.0, msg);

    for (int kind = 0; kind < 2; kind++) {
        int16_t *p = calloc(mfsk_pattern_max_tx_samples(), 2);
        int np = mfsk_pattern_tx(p, kind);
        double pat = worst_oob_db(p, np, fs, MFSK_CENTRE_HZ - half, MFSK_CENTRE_HZ + half);
        snprintf(msg, sizeof msg, "pattern %d: %.1f dB out of band", kind, pat);
        TEST_ASSERT_TRUE_MESSAGE(pat <= -45.0, msg);
        free(p);
    }
    free(x); free(frame);
}

/* Carrier sense.  The ARQ keys only when no burst is arriving, and for MFSK the
 * decoder's sync flag is the only thing that says one is: a 13.5 s frame is on
 * the air for seconds before it can be decoded.  On air an idle receiver
 * answered its application 8 s into the sender's floor frame because the flag
 * came up only in the burst's last symbols; the two ends then keyed over each
 * other every round until UUCP gave up. */
static double gauss(void)
{
    double u1 = ((s_rng = s_rng ^ (s_rng << 13), s_rng ^= s_rng >> 7, s_rng ^= s_rng << 17) >> 11) * (1.0 / 9007199254740992.0);
    double u2 = ((s_rng = s_rng ^ (s_rng << 13), s_rng ^= s_rng >> 7, s_rng ^= s_rng << 17) >> 11) * (1.0 / 9007199254740992.0);
    if (u1 < 1e-300) u1 = 1e-300;
    return sqrt(-2.0 * log(u1)) * cos(2.0 * M_PI * u2);
}

typedef struct { double lag_s; double held; int decoded; int false_steps; } carrier_t;

/* [preroll_s of prior audio | burst | 2 s]; snr_db is in 3 kHz, NAN for no
 * noise; with_burst 0 feeds the same length of noise alone. */
static carrier_t carrier_timeline(double snr_db, int with_burst, double preroll_s)
{
    int bytes = be->bits_per_frame(ctx) / 8;
    int nin   = be->nin(ctx);
    int ndata = be->n_tx_samples(ctx);
    int fs    = be->sample_rate(ctx);
    uint8_t *frame = malloc(bytes);
    for (int i = 0; i < bytes - 2; i++) frame[i] = (uint8_t)(i * 7 + 3);
    uint16_t crc = freedv_gen_crc16(frame, bytes - 2);
    frame[bytes - 2] = crc >> 8; frame[bytes - 1] = crc & 0xff;
    int cap = ndata * 2 + 40000;
    int16_t *pre = calloc(cap, 2), *dat = calloc(cap, 2), *post = calloc(cap, 2);
    int np = be->preamble_tx(ctx, pre);
    int nd = be->rawdata_tx(ctx, dat, frame);
    int ns = be->postamble_tx(ctx, post);
    int preroll = (int)(preroll_s * fs), trail = 2 * fs;
    int blen = np + nd + ns;
    int total = preroll + blen + trail;
    double *x = calloc((size_t)total, sizeof(double));
    double ps = 0.0;
    for (int k = 0; k < blen; k++) {
        double v = k < np ? pre[k] : k < np + nd ? dat[k - np] : post[k - np - nd];
        ps += v * v;
        if (with_burst) x[preroll + k] = v;
    }
    ps /= blen;
    /* Real noise of variance s2 spreads over fs/2: SNR3k = ps / (s2 * 3000 / (fs/2)). */
    double sigma = isnan(snr_db) ? 12.0 / 3.0
                 : sqrt(ps * (fs / 2.0) / (3000.0 * pow(10.0, snr_db / 10.0)));
    int16_t *pb = malloc((size_t)total * 2);
    for (int k = 0; k < total; k++) {
        double v = x[k] + sigma * gauss();
        pb[k] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
    }
    uint8_t *out = calloc(bytes, 1);
    carrier_t r = { -1.0, 0.0, 0, 0 };
    int steps = 0, held = 0, first = -1;
    for (int off = 0; off + nin <= total; off += nin) {
        int n = be->rawdata_rx(ctx, out, &pb[off]);
        int sync = 0; float snr = 0;
        be->get_stats(ctx, &sync, &snr);
        int t = off + nin;
        int in_burst = with_burst && t > preroll && t <= preroll + blen;
        if (in_burst) { steps++; if (sync) { held++; if (first < 0) first = t; } }
        else if (sync && (!with_burst || t <= preroll)) r.false_steps++;
        if (n > 0 && with_burst && memcmp(out, frame, bytes) == 0) r.decoded = 1;
    }
    if (first >= 0) r.lag_s = (double)(first - preroll) / fs;
    r.held = steps ? (double)held / steps : 0.0;
    free(frame); free(pre); free(dat); free(post); free(x); free(pb); free(out);
    return r;
}

/* ---- SNR reading against the channel's ------------------------------- */

/* The receive chain's passband: a radio's SSB filter, 300-2700 Hz, as a
 * windowed-sinc band-pass applied to signal and noise alike. */
#define RX_TAPS 129
static void rx_filter(double *x, int n, int fs, double lo_hz, double hi_hz)
{
    double h[RX_TAPS];
    int c = RX_TAPS / 2;
    for (int k = 0; k < RX_TAPS; k++) {
        int m = k - c;
        double fl = lo_hz / fs, fh = hi_hz / fs;
        double v = m == 0 ? 2.0 * (fh - fl) : (sin(2 * M_PI * fh * m) - sin(2 * M_PI * fl * m)) / (M_PI * m);
        h[k] = v * (0.42 - 0.5 * cos(2 * M_PI * k / (RX_TAPS - 1)) + 0.08 * cos(4 * M_PI * k / (RX_TAPS - 1)));
    }
    double *y = calloc((size_t)n, sizeof(double));
    for (int i = 0; i < n; i++) {
        double a = 0.0;
        for (int k = 0; k < RX_TAPS; k++) { int j = i - k + c; if (j >= 0 && j < n) a += h[k] * x[j]; }
        y[i] = a;
    }
    memcpy(x, y, (size_t)n * sizeof(double));
    free(y);
}

typedef enum { CH_WHITE, CH_SSB_FILTER, CH_HUM } rx_chain_t;

/* One frame of `mode` at snr_db (in 3 kHz, by the noise density in the
 * passband), through the receive chain; the decoder's reading, NAN if the
 * frame did not decode.  CH_HUM: white noise plus mains hum at 60, 120 and
 * 180 Hz, 10 dB over the noise in 3 kHz -- below every mode's tones. */
static float snr_reading(int mode, double snr_db, rx_chain_t chain, uint64_t seed)
{
    be->close(ctx); ctx = be->open(mode);
    s_rng = seed;
    int bytes = be->bits_per_frame(ctx) / 8, ndata = be->n_tx_samples(ctx), fs = be->sample_rate(ctx);
    uint8_t *frame = malloc(bytes);
    for (int i = 0; i < bytes - 2; i++) frame[i] = (uint8_t)(i * 11 + (int)seed);
    uint16_t crc = freedv_gen_crc16(frame, bytes - 2);
    frame[bytes - 2] = crc >> 8; frame[bytes - 1] = crc & 0xff;
    int cap = ndata * 2 + 40000;
    int16_t *pre = calloc(cap, 2), *dat = calloc(cap, 2), *post = calloc(cap, 2);
    int np = be->preamble_tx(ctx, pre), nd = be->rawdata_tx(ctx, dat, frame), ns = be->postamble_tx(ctx, post);
    int lead = fs, blen = np + nd + ns, total = lead + blen + fs;
    double *x = calloc((size_t)total, sizeof(double)), ps = 0.0;
    for (int k = 0; k < blen; k++) {
        double v = k < np ? pre[k] : k < np + nd ? dat[k - np] : post[k - np - nd];
        x[lead + k] = v; ps += v * v;
    }
    ps /= blen;
    double sigma = sqrt(ps * (fs / 2.0) / (3000.0 * pow(10.0, snr_db / 10.0)));
    for (int k = 0; k < total; k++) x[k] += sigma * gauss();
    if (chain == CH_SSB_FILTER) rx_filter(x, total, fs, 300.0, 2700.0);
    if (chain == CH_HUM) {
        double a = sqrt(2.0 * 10.0 * sigma * sigma * 3000.0 / (fs / 2.0) / 3.0);   /* +10 dB, three lines */
        for (int k = 0; k < total; k++)
            for (int hm = 1; hm <= 3; hm++) x[k] += a * sin(2 * M_PI * 60.0 * hm * k / fs + hm);
    }
    int16_t *pb = malloc((size_t)total * 2);
    for (int k = 0; k < total; k++) pb[k] = (int16_t)(x[k] > 32767 ? 32767 : x[k] < -32768 ? -32768 : x[k]);
    uint8_t *out = calloc(bytes, 1);
    float r = NAN;
    int nin = be->nin(ctx);
    for (int off = 0; off + nin <= total; off += nin) {
        int n = be->rawdata_rx(ctx, out, &pb[off]);
        if (n > 0 && !memcmp(out, frame, bytes)) { int sync; float snr; be->get_stats(ctx, &sync, &snr); r = snr; break; }
    }
    free(frame); free(pre); free(dat); free(post); free(x); free(pb); free(out);
    return r;
}

/* The mean reading over seeds that decoded (NAN if none did). */
static float snr_reading_mean(int mode, double snr_db, rx_chain_t chain, int seeds)
{
    double sum = 0.0; int n = 0;
    for (int s = 1; s <= seeds; s++) {
        float r = snr_reading(mode, snr_db, chain, 0x9E3779B97F4A7C15ULL + 7919ULL * (uint64_t)s);
        if (!isnan(r)) { sum += r; n++; }
    }
    return n ? (float)(sum / n) : NAN;
}

/* One frame of `mode` at snr_db on white noise, its second half step_db
 * weaker (a fade inside the frame); the decoder's in-frame spread
 * (rx_fade_db), NAN if the frame did not decode. */
static float fade_reading(int mode, double snr_db, double step_db, uint64_t seed)
{
    be->close(ctx); ctx = be->open(mode);
    s_rng = seed;
    int bytes = be->bits_per_frame(ctx) / 8, ndata = be->n_tx_samples(ctx), fs = be->sample_rate(ctx);
    uint8_t *frame = malloc(bytes);
    for (int i = 0; i < bytes - 2; i++) frame[i] = (uint8_t)(i * 13 + (int)seed);
    uint16_t crc = freedv_gen_crc16(frame, bytes - 2);
    frame[bytes - 2] = crc >> 8; frame[bytes - 1] = crc & 0xff;
    int cap = ndata * 2 + 40000;
    int16_t *pre = calloc(cap, 2), *dat = calloc(cap, 2), *post = calloc(cap, 2);
    int np = be->preamble_tx(ctx, pre), nd = be->rawdata_tx(ctx, dat, frame), ns = be->postamble_tx(ctx, post);
    int lead = fs, blen = np + nd + ns, total = lead + blen + fs;
    double *x = calloc((size_t)total, sizeof(double)), ps = 0.0, g = pow(10.0, -step_db / 20.0);
    for (int k = 0; k < blen; k++) {
        double v = k < np ? pre[k] : k < np + nd ? dat[k - np] : post[k - np - nd];
        ps += v * v;
        if (k >= np + nd / 2) v *= g;
        x[lead + k] = v;
    }
    ps /= blen;
    double sigma = sqrt(ps * (fs / 2.0) / (3000.0 * pow(10.0, snr_db / 10.0)));
    for (int k = 0; k < total; k++) x[k] += sigma * gauss();
    int16_t *pb = malloc((size_t)total * 2);
    for (int k = 0; k < total; k++) pb[k] = (int16_t)(x[k] > 32767 ? 32767 : x[k] < -32768 ? -32768 : x[k]);
    uint8_t *out = calloc(bytes, 1);
    float r = NAN;
    int nin = be->nin(ctx);
    for (int off = 0; off + nin <= total; off += nin) {
        int n = be->rawdata_rx(ctx, out, &pb[off]);
        if (n > 0 && !memcmp(out, frame, bytes)) { r = be->rx_fade_db(ctx); break; }
    }
    free(frame); free(pre); free(dat); free(post); free(x); free(pb); free(out);
    return r;
}

/* The in-frame spread a receiver reads a steady link from ([arq]
 * steady_climb): a frame on white noise holds within 0.6 dB, one whose
 * second half fell 6 dB does not. */
void test_mfsk_modem_in_frame_spread(void)
{
    const int modes[] = { MERCURY_MODE_MFSK, MERCURY_MODE_MFSK_W2 };
    for (int m = 0; m < 2; m++) {
        for (int s = 1; s <= 2; s++) {
            uint64_t seed = 0x2545F4914F6CDD1DULL + 104729ULL * (uint64_t)s;
            float steady = fade_reading(modes[m], 3.0, 0.0, seed);
            float faded = fade_reading(modes[m], 3.0, 6.0, seed);
            char msg[128];
            snprintf(msg, sizeof msg, "mode %d seed %d: steady %.2f dB, faded %.2f dB", modes[m], s, steady, faded);
            TEST_ASSERT_FALSE_MESSAGE(isnan(steady) || isnan(faded), msg);
            TEST_ASSERT_TRUE_MESSAGE(steady > 0.0f && steady <= 0.6f, msg);
            TEST_ASSERT_TRUE_MESSAGE(faded > 0.6f, msg);
        }
    }
}

/* The reading is the channel's, whatever the receiver passes or adds outside
 * the tones, and the same at every geometry.  On air the 2 kHz MFSK read
 * 6.6-7.3 dB over DATAC16 at K7EK and KG9NI and 12.3 dB under at VE4KLM, in
 * the same sessions, while the 1 kHz floor agreed with DATAC16 at all three:
 * its noise bins lay outside the band an SSB filter passes. */
void test_mfsk_modem_snr_reads_the_channel_at_every_geometry(void)
{
    const int modes[] = { MERCURY_MODE_MFSK, MERCURY_MODE_MFSK_W2, MERCURY_MODE_MFSK_N32 };
    const double snrs[] = { -3.0, 5.0 };
    for (size_t i = 0; i < sizeof snrs / sizeof snrs[0]; i++) {
        float white[3], ssb[3], hum[3];
        for (int m = 0; m < 3; m++) {
            white[m] = snr_reading_mean(modes[m], snrs[i], CH_WHITE, 2);
            ssb[m]   = snr_reading_mean(modes[m], snrs[i], CH_SSB_FILTER, 2);
            hum[m]   = snr_reading_mean(modes[m], snrs[i], CH_HUM, 2);
            char msg[128];
            snprintf(msg, sizeof msg, "mode %d at %+.0f dB: white %.2f, SSB filter %.2f, hum %.2f",
                     modes[m], snrs[i], white[m], ssb[m], hum[m]);
            TEST_ASSERT_FALSE_MESSAGE(isnan(white[m]) || isnan(ssb[m]) || isnan(hum[m]), msg);
            /* near the channel, white (the floor reads ~1.3 dB under it, as
             * calibrated against DATAC16 on air) */
            TEST_ASSERT_TRUE_MESSAGE(fabsf(white[m] - (float)snrs[i]) < 2.0f, msg);
            /* the filter's skirts are not news (+2.3 to +2.6 dB at 2 kHz) */
            TEST_ASSERT_TRUE_MESSAGE(fabsf(ssb[m] - white[m]) < 0.6f, msg);
        }
        for (int m = 1; m < 3; m++) {
            char msg[128];
            snprintf(msg, sizeof msg, "mode %d at %+.0f dB against the floor: white %.2f / %.2f, hum %.2f / %.2f",
                     modes[m], snrs[i], white[m], white[0], hum[m], hum[0]);
            /* every geometry as the floor (2 kHz: +3 dB) */
            TEST_ASSERT_TRUE_MESSAGE(fabsf(white[m] - white[0]) < 0.6f, msg);
            /* and hum no worse than the floor takes it (2 kHz: 7-10 dB worse) */
            TEST_ASSERT_TRUE_MESSAGE(fabsf(hum[m] - hum[0]) < 1.5f, msg);
        }
    }
}

void test_mfsk_modem_sync_while_burst_arrives(void)
{
    /* Clean and at the -7 dB the failed on-air run had: seen within a second
     * of the burst's start and held for nearly all of it.  Deeper, the flag
     * can be no better than the preamble search it rides on (-9 dB 5/6,
     * -10 dB 4/6, -11 dB 3/6 over six noise seeds, when this was written). */
    const double snrs[] = { NAN, -7.0 };
    for (size_t i = 0; i < sizeof snrs / sizeof snrs[0]; i++) {
        be->close(ctx); ctx = be->open(MERCURY_MODE_MFSK);
        carrier_t r = carrier_timeline(snrs[i], 1, 15.0);  /* a live receiver has been listening */
        TEST_ASSERT_TRUE(r.lag_s >= 0.0 && r.lag_s < 1.0);
        TEST_ASSERT_TRUE(r.held > 0.9);
        TEST_ASSERT_TRUE(r.decoded);             /* and the frame still decodes */
        TEST_ASSERT_EQUAL_INT(0, r.false_steps);
    }
}

/* The same, one second after the decoder started from nothing -- which is where
 * it is after its own station's TX, and after every burst it decodes (it drops
 * the window).  It used to look for nothing until a whole burst's worth of
 * audio had come in, so for 13 s after unkeying a station was deaf to an MFSK
 * frame and keyed over it: seen on air, a repeated handover landing 1.3 s into
 * the peer's floor frame. */
void test_mfsk_modem_sync_soon_after_open(void)
{
    const double snrs[] = { NAN, -7.0 };
    for (size_t i = 0; i < sizeof snrs / sizeof snrs[0]; i++) {
        be->close(ctx); ctx = be->open(MERCURY_MODE_MFSK);
        carrier_t r = carrier_timeline(snrs[i], 1, 1.0);
        TEST_ASSERT_TRUE(r.lag_s >= 0.0 && r.lag_s < 1.0);
        TEST_ASSERT_TRUE(r.held > 0.9);
        TEST_ASSERT_TRUE(r.decoded);
        TEST_ASSERT_EQUAL_INT(0, r.false_steps);
    }
}

/* A false carrier holds the ARQ off a keydown for up to a frame. */
void test_mfsk_modem_no_carrier_in_noise(void)
{
    for (int k = 0; k < 3; k++) {
        be->close(ctx); ctx = be->open(MERCURY_MODE_MFSK);
        TEST_ASSERT_EQUAL_INT(0, carrier_timeline(0.0, 0, 15.0).false_steps);
    }
}

/* A scan hop cuts a CALL off near its end.  What the receiver holds of it
 * must go with the hop (unsync, as modem.c asks at every LISTEN OFF that hands
 * the radio back), or the next channel's audio completes it.  On air (KG9NI,
 * 1.9.24, 2026-11-16) the hop left 1.3 s of a 13.5 s CALL unheard, and 1.1 s
 * of audio after the scanner came back decoded it, 30 s late: KG9NI answered
 * a caller that had given up and held its scanner 3.7 min.  cut_tail_decodes
 * returns whether the cut frame decodes; unsync drops it first. */
static int cut_tail_decodes(int unsync)
{
    int bytes = be->bits_per_frame(ctx) / 8;
    int nin   = be->nin(ctx);
    uint8_t *frame = malloc(bytes);
    for (int i = 0; i < bytes - 2; i++) frame[i] = (uint8_t)(i * 11 + 5);
    uint16_t crc = freedv_gen_crc16(frame, bytes - 2);
    frame[bytes - 2] = crc >> 8; frame[bytes - 1] = crc & 0xff;

    int cap = be->n_tx_samples(ctx) * 2 + 40000;
    int16_t *pre = calloc(cap, 2), *dat = calloc(cap, 2), *post = calloc(cap, 2);
    int np = be->preamble_tx(ctx, pre);
    int nd = be->rawdata_tx(ctx, dat, frame);
    int ns = be->postamble_tx(ctx, post);

    /* [lead | preamble | data | postamble], then the burst's last ~10 %
     * (1.3 s of 13.5 s, as on air) replaced by noise: the hop. */
    int lead = 4 * nin;
    int burst = np + nd + ns;
    int keep = lead + (burst - burst / 10) / nin * nin;
    int after = (int)(3.0 * 8000) / nin * nin;     /* 3 s of the next channel */
    int total = lead + burst + after;
    int16_t *pb = calloc(total, 2);
    memcpy(pb + lead, pre, (size_t)np * 2);
    memcpy(pb + lead + np, dat, (size_t)nd * 2);
    memcpy(pb + lead + np + nd, post, (size_t)ns * 2);
    double e = 0.0;
    for (int k = 0; k < nd; k++) e += (double)dat[k] * dat[k];
    double sigma = sqrt(e / nd) * 0.05;            /* ~26 dB SNR */
    for (int k = 0; k < total; k++) {
        double v = (k < keep ? pb[k] : 0.0) + sigma * gauss();
        pb[k] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
    }

    uint8_t *out = calloc(bytes, 1);
    int got = 0;
    for (int off = 0; off + nin <= keep && !got; off += nin)
        got = be->rawdata_rx(ctx, out, &pb[off]) > 0;
    TEST_ASSERT_FALSE_MESSAGE(got, "the cut frame decoded before the hop");
    if (unsync) be->unsync(ctx);
    for (int off = keep; off + nin <= total && !got; off += nin)
        got = be->rawdata_rx(ctx, out, &pb[off]) > 0 && !memcmp(out, frame, bytes);

    free(frame); free(pre); free(dat); free(post); free(pb); free(out);
    return got;
}

void test_mfsk_modem_unsync_drops_a_frame_cut_by_a_hop(void)
{
    TEST_ASSERT_NOT_NULL(be->unsync);
    /* Without it the next channel's audio completes the frame (the bug)... */
    TEST_ASSERT_TRUE_MESSAGE(cut_tail_decodes(0), "a cut frame no longer completes: the test lost its point");
    be->close(ctx); ctx = be->open(MERCURY_MODE_MFSK);
    /* ...and with it, nothing decodes. */
    TEST_ASSERT_FALSE(cut_tail_decodes(1));
}

/* A train of nb bursts back to back, burst i's CRC broken where bad[i], then
 * trail_s of noise: how long the sync flag stays up once the train is over,
 * and over how much of the last burst it is up (from 1.5 s in to 0.3 s
 * before its end).  clock: receiver samples per transmitted one (1.0
 * nominal).  r_at_s >= 0: another station's burst R as well, starting that
 * long into the train, r_db weaker; r_held is how much of R past the
 * train's end the sync flag is up over (to 0.3 s before R's end).
 * no_pre0: burst 0 is sent without its preamble, so it can only decode on
 * its postamble.  pat > 0: other frame contents, one set per pat.
 * agc: the receiver's gain control (rig_agc).
 * dial_hz: shift the whole train before the clock error. */
typedef struct { double after_s; double last_held; double r_held; int decoded, receipts; } train_t;
typedef struct { double clock, r_at_s, r_db; int no_pre0; int pat; int agc; double dial_hz; } train_opt_t;
#define AGC_NONE  0
#define AGC_HL2   1   /* audioio/hl2_dsp.c: 20 ms blocks to a constant level, behind a 2950 Hz filter */
#define AGC_SLOW  2   /* a slow radio: fast attack, 0.5 s hang, 10 dB/s recovery */
#define TRAIN_MAX 3
/* The receiver's gain control, applied to the whole recording (signal and noise together, as
 * the rig does) and then scaled to a fixed level.  AGC_HL2 is the rule in audioio/hl2_dsp.c:
 * per 20 ms block the gain moves a tenth of the way, in dB, to the level that would give the
 * target; its audio goes through a 2950 Hz low-pass first.  AGC_SLOW attacks within a block,
 * holds 0.5 s, then recovers at 10 dB/s. */
static void rig_agc(double *v, int n, int fs, int kind)
{
    const int blk = fs / 50;
    const double target = 2000.0;
    if (kind == AGC_HL2) {                       /* 2950 Hz low-pass, 101-tap Hamming-windowed sinc */
        enum { NT = 101 };
        double h[NT], hs = 0.0;
        for (int i = 0; i < NT; i++) {
            double t = i - (NT - 1) / 2.0, w = 0.54 - 0.46 * cos(2.0 * M_PI * i / (NT - 1));
            double fc = 2950.0 / fs;
            h[i] = (t == 0.0 ? 2.0 * fc : sin(2.0 * M_PI * fc * t) / (M_PI * t)) * w;
            hs += h[i];
        }
        double *y = calloc((size_t)n, sizeof *y);
        for (int k = 0; k < n; k++) {
            double a = 0.0;
            for (int i = 0; i < NT && i <= k; i++) a += h[i] * v[k - i];
            y[k] = a / hs;
        }
        memcpy(v, y, (size_t)n * sizeof *v);
        free(y);
    }
    double g = 0.0;
    int hang = 0;
    for (int b0 = 0; b0 + blk <= n; b0 += blk) {
        double sq = 0.0;
        for (int i = 0; i < blk; i++) sq += v[b0 + i] * v[b0 + i];
        double rms = sqrt(sq / blk), g0 = g, g1;
        double want = rms > 1e-9 ? target / rms : g0;
        if (g0 <= 0.0) g1 = want;
        else if (kind == AGC_HL2) g1 = g0 * pow(want / g0, 0.1);
        else if (want < g0) { g1 = want; hang = (int)(0.5 * 50); }
        else if (hang > 0) { g1 = g0; hang--; }
        else { g1 = g0 * pow(10.0, 10.0 / 50.0 / 20.0); if (g1 > want) g1 = want; }
        if (g0 <= 0.0) g0 = g1;
        for (int i = 0; i < blk; i++)
            v[b0 + i] *= g0 + (g1 - g0) * (i + 1) / blk;
        g = g1;
    }
}
static train_t burst_train_ex(double snr_db, const int *bad, int nb, int seed, double trail_s,
                              train_opt_t o)
{
    TEST_ASSERT_TRUE_MESSAGE(nb >= 1 && nb <= TRAIN_MAX, "burst_train: 1 to TRAIN_MAX bursts");
    s_rng = 0x9E3779B97F4A7C15ULL + (uint64_t)seed * 7919;
    int bytes = be->bits_per_frame(ctx) / 8, nin = be->nin(ctx);
    int ndata = be->n_tx_samples(ctx), fs = be->sample_rate(ctx);
    int cap = ndata * 2 + 40000;
    int16_t *pre = calloc(cap, 2), *post = calloc(cap, 2), *dat[TRAIN_MAX + 1];
    uint8_t *fr[TRAIN_MAX + 1];
    int np = be->preamble_tx(ctx, pre), ns = be->postamble_tx(ctx, post), nd = 0;
    int nf = nb + (o.r_at_s >= 0.0 ? 1 : 0);    /* R's frame is the last */
    for (int b = 0; b < nf; b++) {
        fr[b] = malloc(bytes); dat[b] = calloc(cap, 2);
        for (int i = 0; i < bytes - 2; i++)
            fr[b][i] = (uint8_t)(o.pat > 0 ? i * 13 + 3 + 31 * (o.pat + b) : i * (7 + 6 * b) + 3 + 2 * b);
        uint16_t crc = freedv_gen_crc16(fr[b], bytes - 2);
        fr[b][bytes - 2] = crc >> 8;
        fr[b][bytes - 1] = (uint8_t)((crc & 0xff) ^ (b < nb && bad[b] ? 0x55 : 0));
        nd = be->rawdata_tx(ctx, dat[b], fr[b]);
    }
    int blen = np + nd + ns, preroll = 5 * fs;
    int r0 = o.r_at_s >= 0.0 ? preroll + (int)(o.r_at_s * fs) : 0;
    int last = preroll + nb * blen > r0 + (o.r_at_s >= 0.0 ? blen : 0) ? preroll + nb * blen : r0 + blen;
    int total = last + (int)(trail_s * fs);
    double *x = calloc((size_t)total, sizeof(double)), ps = 0.0;
    for (int b = 0; b < nb; b++)
        for (int k = 0; k < blen; k++) {
            double v = k < np ? (b == 0 && o.no_pre0 ? 0.0 : pre[k]) : k < np + nd ? dat[b][k - np] : post[k - np - nd];
            x[preroll + b * blen + k] = v;
            ps += v * v;
        }
    ps /= (double)nb * blen;
    if (o.r_at_s >= 0.0) {
        double g = pow(10.0, -o.r_db / 20.0);
        for (int k = 0; k < blen; k++)
            x[r0 + k] += g * (k < np ? pre[k] : k < np + nd ? dat[nb][k - np] : post[k - np - nd]);
    }
    double sigma = sqrt(ps * (fs / 2.0) / (3000.0 * pow(10.0, snr_db / 10.0)));
    int16_t *tx = malloc((size_t)total * 2);
    for (int k = 0; k < total; k++) x[k] += sigma * gauss();
    if (o.agc) rig_agc(x, total, fs, o.agc);
    for (int k = 0; k < total; k++) {
        double v = x[k];
        tx[k] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
    }
    int m = total;
    if (o.dial_hz != 0.0) shift_hz(tx, total, o.dial_hz, fs);
    int16_t *pb = o.clock != 1.0 ? resample_clock(tx, total, o.clock, &m) : tx;
    uint8_t *out = calloc(bytes, 1);
    /* times at the receiver */
    double end = o.clock * (preroll + nb * blen) / fs, last0 = o.clock * (preroll + (nb - 1) * blen) / fs;
    double rend = o.clock * (r0 + blen) / fs;
    train_t r = {0};
    int steps = 0, held = 0, rsteps = 0, rheld = 0;
    for (int off = 0; off + nin <= m; off += nin) {
        int n = be->rawdata_rx(ctx, out, &pb[off]);
        int sync = 0; float snr = 0;
        be->get_stats(ctx, &sync, &snr);
        double t = (double)(off + nin) / fs;
        if (n > 0) r.receipts++;
        for (int b = 0; n > 0 && b < nf; b++)
            if (!memcmp(out, fr[b], bytes)) r.decoded |= 1 << b;
        if (t > end + 0.05 && sync && (o.r_at_s < 0.0 || t > rend + 0.05)) r.after_s += (double)nin / fs;
        if (t > last0 + 1.5 && t <= end - 0.3) { steps++; held += sync; }
        if (o.r_at_s >= 0.0 && t > end + 0.3 && t <= rend - 0.3) { rsteps++; rheld += sync; }
    }
    r.last_held = steps ? (double)held / steps : 0.0;
    r.r_held = rsteps ? (double)rheld / rsteps : 0.0;
    for (int b = 0; b < nf; b++) { free(fr[b]); free(dat[b]); }
    if (pb != tx) free(pb);
    free(pre); free(post); free(x); free(tx); free(out);
    return r;
}
static train_t burst_train(double snr_db, const int *bad, int nb, int seed, double trail_s)
{
    return burst_train_ex(snr_db, bad, nb, seed, trail_s, (train_opt_t){ 1.0, -1.0, 0.0 });
}

/* One good MFSK500 frame, then noise: no carrier.  The frame decoded before its
 * postamble was all in, and carrier sense took a match on the rest of it for a
 * new burst: sync up to 24 s, on about 2 % of frame contents.  Seeds that held:
 * 10, 70 and 92 at 5 dB, and at 20 dB 70, which also guards the slack in
 * mfsk_rx_consume (it holds with a quarter symbol); 155 held only with a
 * wider carrier search (#827). */
void test_mfsk_modem_no_carrier_after_a_decoded_frame(void)
{
    static const struct { double snr; int seed; } c[] = {
        { 5.0, 10 }, { 5.0, 70 }, { 5.0, 92 }, { 20.0, 70 }, { 20.0, 155 },
    };
    static const int good[1] = {0};
    char msg[96], acc[600] = "";
    for (size_t i = 0; i < sizeof c / sizeof c[0]; i++) {
        be->close(ctx); ctx = be->open(MERCURY_MODE_MFSK_N32);
        train_t r = burst_train_ex(c[i].snr, good, 1, c[i].seed, 4.0,
                                   (train_opt_t){ .clock = 1.0, .r_at_s = -1.0, .pat = c[i].seed });
        TEST_ASSERT_TRUE_MESSAGE(r.decoded & 1, "the frame did not decode");
        if (r.after_s >= 0.5) {
            snprintf(msg, sizeof msg, "%.0f dB seed %d: sync %.1f s after it; ", c[i].snr, c[i].seed, r.after_s);
            strncat(acc, msg, sizeof acc - strlen(acc) - 1);
        }
    }
    be->close(ctx); ctx = be->open(MERCURY_MODE_MFSK);
    TEST_ASSERT_TRUE_MESSAGE(acc[0] == 0, acc);
}

/* A burst that fails stays in the window, and carrier sense took a preamble
 * match on its last symbols -- the postamble is the preamble two symbols
 * late on half its tones -- for a new burst: sync held for up to a burst's
 * length after the sender had unkeyed, and the ARQ held its turn for it (on
 * air, KG9NI 2026-11-27 02:44:10Z: 13.5 s, and K7EK's BBS hung up as the
 * reply went out).  Each case here held sync 12-13 s.
 *
 * Not fixed: a random match inside a lost burst's payload, which carrier
 * sense scans afresh once the burst is resident (-4 dB, one burst, seed 2:
 * sync 8.7 s after it).  Skipping the payload would hide another station's
 * preamble there (test_mfsk_modem_carrier_on_a_burst_inside_a_lost_one): a
 * false hold costs time, a missed carrier a collision. */
void test_mfsk_modem_no_carrier_after_a_lost_frame(void)
{
    static const struct { double snr; int nb; int bad[3]; int seed; } c[] = {
        { 30.0, 2, {0, 1}, 0 },     /* the tail: two symbols before the postamble */
        { -4.0, 2, {0, 1}, 2 },     /* ...four before it */
    };
    char msg[96];
    for (size_t i = 0; i < sizeof c / sizeof c[0]; i++) {
        be->close(ctx); ctx = be->open(MERCURY_MODE_MFSK);
        train_t r = burst_train(c[i].snr, c[i].bad, c[i].nb, c[i].seed, 15.0);
        snprintf(msg, sizeof msg, "case %zu: sync %.1f s after the last burst", i, r.after_s);
        TEST_ASSERT_TRUE_MESSAGE(r.after_s < 0.5, msg);
    }
}

/* A lost reply can release sync, then catch the postamble as a new
 * preamble while the decoder is still checking the original burst's
 * clock range. Here it does so for just 160 ms, below the after_s bound
 * above, but long enough to make ARQ hold another 13 s. */
void test_mfsk_modem_lost_tail_does_not_restart_sync(void)
{
    mercury_prng_t rng;
    mercury_prng_seed(&rng, 33150);
    int fs = be->sample_rate(ctx), nin = be->nin(ctx);
    int lead = 5 * fs + mercury_prng_u31(&rng) % (4 * nin);
    uint8_t frame[100], out[100];
    TEST_ASSERT_EQUAL_INT(sizeof(frame) * 8, be->bits_per_frame(ctx));
    for (size_t i = 0; i < sizeof(frame) - 2; i++)
        frame[i] = (uint8_t)(mercury_prng_u31(&rng) >> 23);
    uint16_t crc = freedv_gen_crc16(frame, sizeof(frame) - 2);
    frame[sizeof(frame) - 2] = crc >> 8;
    frame[sizeof(frame) - 1] = (uint8_t)crc;

    int capacity = lead + 2 * be->n_tx_samples(ctx) + 2 * fs;
    int16_t *audio = calloc((size_t)capacity, sizeof(*audio));
    TEST_ASSERT_NOT_NULL(audio);
    int end = lead;
    end += be->preamble_tx(ctx, audio + end);
    end += be->rawdata_tx(ctx, audio + end, frame);
    end += be->postamble_tx(ctx, audio + end);

    /* Erase 4.1-9 s of the burst and add noise at -8 dB in 3 kHz. */
    double p = 0.0;
    for (int i = lead; i < end; i++) p += (double)audio[i] * audio[i];
    double sigma = sqrt(p / (end - lead) * (fs / 2.0) / 3000 * pow(10, 0.8));
    for (int i = 0; i < end + 2 * fs; i++) {
        double x = i >= lead + 41 * fs / 10 && i < lead + 9 * fs ? 0.0 : audio[i];
        double v = 0.1 * (x + sigma * mercury_prng_gaussian(&rng));
        audio[i] = (int16_t)lrint(fmin(32767, fmax(-32767, v)));
    }

    int starts = 0, prev = 0, decoded = 0;
    for (int i = 0; i + nin <= end + 2 * fs; i += nin) {
        decoded += be->rawdata_rx(ctx, out, audio + i) > 0;
        int sync = 0;
        float snr;
        be->get_stats(ctx, &sync, &snr);
        if (sync && !prev) starts++;
        prev = sync;
    }
    free(audio);
    TEST_ASSERT_EQUAL_INT(0, decoded);
    TEST_ASSERT_EQUAL_INT(1, starts);
    TEST_ASSERT_FALSE(prev);
}

/* This station starts inside the last burst's tail, just outside the
 * two-symbol postamble alias. Rejecting that whole region before CRC
 * failure lost the preamble and let ARQ's reservation lapse while R
 * was still sending, even though its payload eventually decoded. */
void test_mfsk_modem_senses_a_burst_near_an_unsettled_tail(void)
{
    static const int bad[] = {1};
    const double clock = 1.01, at = 25.47;
    be->close(ctx);
    ctx = be->open(MERCURY_MODE_MFSK_N32);
    TEST_ASSERT_NOT_NULL(ctx);
    train_t r = burst_train_ex(-8.0, bad, 1, 10, 2.0,
                               (train_opt_t){ .clock = clock, .r_at_s = at, .pat = 10 });
    TEST_ASSERT_TRUE(r.decoded & 2);
    long hits[16], start = lround(clock * (5.0 + at) * be->sample_rate(ctx));
    int n = mfsk_carrier_hits(ctx, hits, 16);
    for (int i = 0; i < n; i++)
        if (labs(hits[i] - start) <= be->nin(ctx)) return;
    TEST_FAIL_MESSAGE("missed the overlapping station's preamble");
}

/* ...and after a lost burst at a sample clock off by a few tenths of a percent, on MFSK500
 * as well, whose 320-symbol payload hosts preamble-shaped phantoms: a hit inside it armed a
 * carrier that held sync on a quiet channel for up to a phantom's whole length (#691).  The
 * scan for a second preamble (#802) cut the count of runs that hold; the continuation test
 * (mfsk_cs_continues) cuts how long: a phantom is noise once the host has ended, a real burst
 * is not, so a carrier that began inside a held one is judged by its tone share past the host's end.
 * MFSK500 at -4 dB, seed 0: 20.3 / 13.4 / 13.1 s before, 3.7 / 3.4 / 3.5 s now (x0.996 / x1.004
 * / x1.000).  0.5 s cannot be reached by a test like this one: it needs K = 32 symbols of
 * evidence past the host's postamble and margin (about 3.4 s on MFSK500), so the bound on the
 * three MFSK500 cells (MERCURY_MODE_MFSK_N32) is that evidence time with a margin, not 0.5 s
 * (#691, Pedro's call).  Two bounds per cell: `bound`, the ceiling, 4.5 s; and `now`, this
 * branch's own seed-0 value plus 0.5 s, which a change that lengthens a hold fails.  A
 * phantom that reads over the threshold (1.13 once in the tests) is still held, to its end. */
void test_mfsk_modem_no_carrier_after_a_lost_frame_off_clock(void)
{
    static const struct { int mode; double clock; double snr; double bound; double now; } c[] = {
        { MERCURY_MODE_MFSK,     0.996, -4.0, 0.5,  0.5  },
        { MERCURY_MODE_MFSK,     1.004, 30.0, 0.5,  0.5  },
        { MERCURY_MODE_MFSK_N32, 0.996, -4.0, 4.5,  4.2  },
        { MERCURY_MODE_MFSK_N32, 1.004, -4.0, 4.5,  3.9  },
        { MERCURY_MODE_MFSK_N32, 1.0,   -4.0, 4.5,  4.0  },
    };
    static const int bad[1] = {1};
    char msg[128], acc[512] = "";
    for (size_t i = 0; i < sizeof c / sizeof c[0]; i++) {
        be->close(ctx); ctx = be->open(c[i].mode);
        train_t r = burst_train_ex(c[i].snr, bad, 1, 0, 30.0, (train_opt_t){ c[i].clock, -1.0, 0.0 });
        double lim = c[i].now < c[i].bound ? c[i].now : c[i].bound;
        if (r.after_s >= lim) {
            snprintf(msg, sizeof msg, "case %zu (x%.3f, %.0f dB): sync %.1f s, bound %.1f s; ",
                     i, c[i].clock, c[i].snr, r.after_s, lim);
            strncat(acc, msg, sizeof acc - strlen(acc) - 1);
        }
    }
    be->close(ctx); ctx = be->open(MERCURY_MODE_MFSK);
    TEST_ASSERT_TRUE_MESSAGE(acc[0] == 0, acc);
}

/* Another station's burst R that begins inside a held one is SENSED -- carrier sense hits its
 * preamble -- not merely held over by luck: sync over R's tail also comes from a phantom hit
 * in the lost burst's payload that happens to outlast it, which is what carried trunk through
 * most of these cells.  R is 3 dB weaker than the train, a frame is lost (CRC broken), R begins
 * at 5 % + 3 % x k of the frame; the positions are ones where trunk senses no preamble of R
 * (floor +20 dB x0.996: none of 30; floor 0 dB x0.996: 20 of 30 missed).  A hit within 5
 * symbols of R's start counts (#691). */
void test_mfsk_modem_senses_a_burst_inside_a_lost_one(void)
{
    static const struct { int mode; double clock; double snr; int k[3]; } c[] = {
        { MERCURY_MODE_MFSK,     0.996, 20.0, {  0, 12, 24 } },
        { MERCURY_MODE_MFSK,     0.996,  0.0, {  0,  8, 20 } },
        { MERCURY_MODE_MFSK_N32, 0.996,  0.0, {  0, 10, 20 } },
    };
    static const int bad[1] = {1};
    char msg[256], acc[1024] = "";
    for (size_t i = 0; i < sizeof c / sizeof c[0]; i++)
        for (int j = 0; j < 3; j++) {
            be->close(ctx); ctx = be->open(c[i].mode);
            int fs = be->sample_rate(ctx), tol = 5 * be->nin(ctx);
            double frame_s = (double)be->n_tx_samples(ctx) / fs, at = frame_s * (0.05 + 0.03 * c[i].k[j]);
            (void)burst_train_ex(c[i].snr, bad, 1, c[i].k[j], 3.0, (train_opt_t){ c[i].clock, at, 3.0 });
            long hits[16], r0 = (long)(c[i].clock * (5.0 * fs + at * fs));   /* R's start, input samples */
            int n = mfsk_carrier_hits(ctx, hits, 16), seen = 0;
            for (int h = 0; h < n; h++)
                if (labs(hits[h] - r0) <= tol) seen = 1;
            if (!seen) {
                snprintf(msg, sizeof msg, "case %zu (x%.3f, %.0f dB) k=%d: no hit within 5 symbols of R at %ld; ",
                         i, c[i].clock, c[i].snr, c[i].k[j], r0);
                strncat(acc, msg, sizeof acc - strlen(acc) - 1);
            }
        }
    be->close(ctx); ctx = be->open(MERCURY_MODE_MFSK);
    TEST_ASSERT_TRUE_MESSAGE(acc[0] == 0, acc);
}

/* Seeds per case of the tests that hold a burst begun inside a lost one.  One thread runs
 * them, so more seeds show ThreadSanitizer nothing: with 8 this program alone took over
 * 19 minutes of the CI job's 45. */
#if defined(__SANITIZE_THREAD__)
#define HELD_SEEDS 1
#else
#define HELD_SEEDS 8
#endif

/* How long one burst of the open mode is on the air, in seconds. */
static double burst_len_s(void)
{
    int cap = be->n_tx_samples(ctx) * 2 + 40000;
    int16_t *b = calloc(cap, 2);
    int n = be->preamble_tx(ctx, b);
    n += be->n_tx_samples(ctx);
    n += be->postamble_tx(ctx, b);
    free(b);
    return (double)n / be->sample_rate(ctx);
}

/* Another station's burst R that begins inside the LAST burst of a longer train -- a good
 * frame, then two lost -- and is a little weaker than the train: it is on the air and must
 * stay sensed.  The continuation test (tone share: see mfsk_cs_tone_share) reads the stretch past the host; after a good frame the window is cleared, so the host
 * is the first LOST burst, and once the second lost burst has expired
 * that burst is the host: the quiet audio before it is the first lost burst itself, which
 * is louder than R, so a test that compares R's power with that floor reads R as noise and
 * releases it (Pedro's review of #820); the tone-share test does not use a floor.  Lost =
 * sync over less than 90 % of the rest of R.  R begins at a quarter, half and three
 * quarters of the last burst, 8 seeds each.  One miss a mode is allowed: with R at three
 * quarters, MFSK seed 5 and MFSK500 seed 7 lose R on mercuryv2 as well (R begins inside the
 * host's postamble).  MERCURY_REPRO_PRINT=1 prints each miss and the count per cell. */
void test_mfsk_modem_keeps_a_burst_inside_the_last_of_three(void)
{
    static const struct { int mode; double snr; const char *name; } c[] = {
        { MERCURY_MODE_MFSK,     0.0, "MFSK" },
        { MERCURY_MODE_MFSK_N32, 0.0, "MFSK500" },
        { MERCURY_MODE_MFSK_W2,  3.0, "MFSK2K" },
    };
    static const int bad[3] = { 0, 1, 1 };
    static const double frac[3] = { 0.25, 0.5, 0.75 };
    char msg[160], acc[480] = "";
    for (size_t i = 0; i < sizeof c / sizeof c[0]; i++) {
        be->close(ctx); ctx = be->open(c[i].mode);
        double blen = burst_len_s();
        int lost = 0, runs = 0;
        for (int f = 0; f < 3; f++)
            for (int seed = 0; seed < HELD_SEEDS; seed++) {
                be->close(ctx); ctx = be->open(c[i].mode);
                double at = (2.0 + frac[f]) * blen;
                train_t r = burst_train_ex(c[i].snr, bad, 3, seed, 8.0, (train_opt_t){ 1.0, at, 3.0 });
                runs++;
                if (r.r_held < 0.9) {
                    lost++;
                    if (getenv("MERCURY_REPRO_PRINT")) fprintf(stderr, "    lost: %s at %.2f, seed %d, held %.2f\n", c[i].name, frac[f], seed, r.r_held);
                }
            }
        if (getenv("MERCURY_REPRO_PRINT"))
            fprintf(stderr, "  %-8s host %+.0f dB, R 3 dB weaker: R lost in %d of %d\n", c[i].name, c[i].snr, lost, runs);
        if (lost > 1) {
            snprintf(msg, sizeof msg, "%s: R lost in %d of %d; ", c[i].name, lost, runs);
            strncat(acc, msg, sizeof acc - strlen(acc) - 1);
        }
    }
    be->close(ctx); ctx = be->open(MERCURY_MODE_MFSK);
    TEST_ASSERT_TRUE_MESSAGE(acc[0] == 0, acc);
}

/* ...and behind an AGC.  The old continuation test compared R's power past the host with the
 * floor from before it, and a gain control changes the gain in between: with the host
 * loud enough to pull the gain down, the stretch past the host is amplified back up, and
 * noise there reads as loud as signal plus noise did before.  The tone share is a ratio of
 * one stretch's energies and cannot be moved so; and the test runs on MFSK500 only.  One lost burst, R inside it
 * at a quarter, half and three quarters, 8 seeds each (Pedro's review of #820).  One miss a
 * case is allowed: 0 of 24 on x86-64 in every case, but on i386 (x87) the HL2 case at -4 dB
 * lost R once in 24 (CI, 2026-12-28), a weak R near the limit where one seed flips with the
 * arithmetic.  The power test lost 12 to 20 of 24 in these cases. */
void test_mfsk_modem_keeps_a_burst_behind_an_agc(void)
{
    static const struct { int mode; double snr, r_db; int agc; const char *name; } c[] = {
        { MERCURY_MODE_MFSK_W2,  5.0, 0.0, AGC_HL2,  "MFSK2K host +5, R +5, HL2" },
        { MERCURY_MODE_MFSK_W2,  0.0, 0.0, AGC_HL2,  "MFSK2K host 0, R 0, HL2" },
        { MERCURY_MODE_MFSK_W2, -4.0, 0.0, AGC_HL2,  "MFSK2K host -4, R -4, HL2" },
        { MERCURY_MODE_MFSK_W2, 10.0, 5.0, AGC_SLOW, "MFSK2K host +10, R +5, slow radio" },
        { MERCURY_MODE_MFSK,    -4.0, 3.0, AGC_HL2,  "MFSK host -4, R -7, HL2" },
    };
    static const int bad[1] = { 1 };
    static const double frac[3] = { 0.25, 0.5, 0.75 };
    char msg[200], acc[1024] = "";
    for (size_t i = 0; i < sizeof c / sizeof c[0]; i++) {
        int lost = 0, runs = 0;
        for (int f = 0; f < 3; f++)
            for (int seed = 0; seed < HELD_SEEDS; seed++) {
                be->close(ctx); ctx = be->open(c[i].mode);
                double at = frac[f] * burst_len_s();
                train_t r = burst_train_ex(c[i].snr, bad, 1, seed, 8.0,
                                           (train_opt_t){ 1.0, at, c[i].r_db, 0, 0, c[i].agc });
                runs++;
                if (r.r_held < 0.9) lost++;
            }
        if (getenv("MERCURY_REPRO_PRINT"))
            fprintf(stderr, "  %-36s R lost in %d of %d\n", c[i].name, lost, runs);
        if (lost > 1) {
            snprintf(msg, sizeof msg, "%s: R lost in %d of %d; ", c[i].name, lost, runs);
            strncat(acc, msg, sizeof acc - strlen(acc) - 1);
        }
    }
    be->close(ctx); ctx = be->open(MERCURY_MODE_MFSK);
    TEST_ASSERT_TRUE_MESSAGE(acc[0] == 0, acc);
}

/* A phantom carrier is released once its window shows no preamble where it was, and the
 * held look skips the P + 1 symbols after a held carrier, so another station's burst that
 * began 1 to P symbols after the phantom was never looked for: sensed only if it began
 * before or after that stretch (#802 review).  Plant a phantom (mfsk_carrier_plant, as a hit
 * inside a lost payload would be held) k symbols before a real burst's start, and the burst
 * must still be sensed. */
void test_mfsk_modem_senses_a_burst_just_after_a_released_phantom(void)
{
    static const int modes[] = { MERCURY_MODE_MFSK, MERCURY_MODE_MFSK_N32 };
    char msg[160], acc[480] = "";
    for (size_t mi = 0; mi < sizeof modes / sizeof modes[0]; mi++)
    {
        be->close(ctx); ctx = be->open(modes[mi]);
        s_rng = 0x9E3779B97F4A7C15ULL + (uint64_t)mi * 104729;
        int bytes = be->bits_per_frame(ctx) / 8, nin = be->nin(ctx);
        int ndata = be->n_tx_samples(ctx), fs = be->sample_rate(ctx), cap = ndata * 2 + 40000;
        int16_t *pre = calloc(cap, 2), *dat = calloc(cap, 2), *post = calloc(cap, 2);
        int np = be->preamble_tx(ctx, pre), ns = be->postamble_tx(ctx, post);
        uint8_t *fr = malloc(bytes), *out = calloc(bytes, 1);
        for (int i = 0; i < bytes - 2; i++) fr[i] = (uint8_t)(i * 13 + 5);
        uint16_t crc = freedv_gen_crc16(fr, bytes - 2);
        fr[bytes - 2] = crc >> 8; fr[bytes - 1] = (uint8_t)(crc & 0xff);
        int nd = be->rawdata_tx(ctx, dat, fr);
        int P = np / nin;
        TEST_ASSERT_TRUE_MESSAGE(P >= 4, "the preamble is shorter than the case");
        for (int k = 3; k <= P && k <= 4; k++) {    /* a phantom's window tolerates 2 symbols: 3 and 4 are released */
            be->close(ctx); ctx = be->open(modes[mi]);   /* its hits are this case's alone */
            int preroll = 5 * fs, total = preroll + np + nd + ns + 3 * fs;
            double *x = calloc((size_t)total, sizeof(double)), ps = 0.0;
            int blen = np + nd + ns;
            for (int j = 0; j < blen; j++) {
                double v = j < np ? pre[j] : j < np + nd ? dat[j - np] : post[j - np - nd];
                x[preroll + j] = v; ps += v * v;
            }
            ps /= blen;
            double sigma = sqrt(ps * (fs / 2.0) / (3000.0 * pow(10.0, 3.0)));   /* 30 dB */
            int16_t *tx = malloc((size_t)total * 2);
            for (int j = 0; j < total; j++) {
                double v = x[j] + sigma * gauss();
                tx[j] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
            }
            s_rng = 0x9E3779B97F4A7C15ULL + (uint64_t)mi * 104729 + (uint64_t)k;
            long plant_at = (long)preroll - (long)k * nin, r0 = preroll;
            int planted = 0;
            for (int off = 0; off + nin <= total; off += nin) {
                if (!planted && off + nin >= plant_at) { mfsk_carrier_plant(ctx, plant_at); planted = 1; }
                (void)be->rawdata_rx(ctx, out, &tx[off]);
            }
            long hits[16];
            int n = mfsk_carrier_hits(ctx, hits, 16), seen = 0;
            for (int j = 0; j < n; j++)
                if (labs(hits[j] - r0) <= (long)nin) seen = 1;     /* within a symbol: the planted phantom, k >= 3 away, does not count */
            if (!seen) {
                snprintf(msg, sizeof msg, "mode %d: no hit within a symbol of the burst at %ld (phantom %d symbols before it); ",
                         modes[mi], r0, k);
                strncat(acc, msg, sizeof acc - strlen(acc) - 1);
            }
            free(x); free(tx);
        }
        free(pre); free(dat); free(post); free(fr); free(out);
    }
    be->close(ctx); ctx = be->open(MERCURY_MODE_MFSK);
    TEST_ASSERT_TRUE_MESSAGE(acc[0] == 0, acc);
}

/* ...and the burst right behind a lost one is still sensed, all of it: its
 * preamble starts P symbols past the lost one's postamble, and the postamble
 * search's own alias -- a "postamble" two symbols into that preamble -- must
 * not hide it. */
void test_mfsk_modem_carrier_on_a_burst_behind_a_lost_one(void)
{
    static const int bad[2] = {1, 0};
    char msg[96];
    for (int seed = 0; seed < 2; seed++) {
        be->close(ctx); ctx = be->open(MERCURY_MODE_MFSK);
        train_t r = burst_train(30.0, bad, 2, seed, 3.0);
        snprintf(msg, sizeof msg, "seed %d: sync over %.0f %% of the second burst", seed, 100.0 * r.last_held);
        TEST_ASSERT_TRUE_MESSAGE(r.last_held >= 0.95, msg);
        TEST_ASSERT_TRUE_MESSAGE(r.decoded & 2, "the second burst did not decode");
    }
}

/* Another station's burst R inside a lost one: carrier sense must see R,
 * the overlap being often why the first was lost.  A skip over the failed
 * burst's payload, as this fix was first written, hid R: sync over R past
 * the lost burst's end 0.000 to 0.926 in a probe of 12 runs (Rafael's
 * #684 review), against 1.000 without it.  Unsensed, LBT and m_watch key
 * over R (specs/turns, Mut_csmiss). */
void test_mfsk_modem_carrier_on_a_burst_inside_a_lost_one(void)
{
    static const int bad[1] = {1};
    static const double at[] = { 2.0, 5.0, 8.0, 11.0 };
    char msg[96];
    for (size_t i = 0; i < sizeof at / sizeof at[0]; i++) {
        be->close(ctx); ctx = be->open(MERCURY_MODE_MFSK);
        train_t r = burst_train_ex(20.0, bad, 1, (int)i, 3.0, (train_opt_t){ 1.0, at[i], 3.0 });
        snprintf(msg, sizeof msg, "R %.0f s in: sync over %.0f %% of R past the lost burst",
                 at[i], 100.0 * r.r_held);
        TEST_ASSERT_TRUE_MESSAGE(r.r_held >= 0.95, msg);
    }
}

/* The continuation test must not release a real burst: R inside a lost burst, both at the
 * channel's fringe, still holds sync over R's tail once the host has ended.  The lost burst is
 * at -4 dB; R is 3 dB weaker on the floor mode (-7 dB: the weakest it is detected at all there,
 * R at -10 dB reads 0 % on trunk too) and 6 dB weaker on MFSK500 (-10 dB).  K = 32 symbols at a tone share of 1.30
 * keeps R to there; K = 16 at 1.12 released real bursts from -10 dB on the floor (#691). */
void test_mfsk_modem_holds_a_weak_burst_inside_a_lost_one(void)
{
    static const struct { int mode; double snr; double r_db; } c[] = {
        { MERCURY_MODE_MFSK,     -4.0, 3.0 },
        { MERCURY_MODE_MFSK_N32, -4.0, 6.0 },
    };
    static const int bad[1] = {1};
    static const double at[] = { 2.0, 5.0, 8.0 };
    char msg[160], acc[640] = "";
    for (size_t i = 0; i < sizeof c / sizeof c[0]; i++)
        for (size_t j = 0; j < sizeof at / sizeof at[0]; j++) {
            be->close(ctx); ctx = be->open(c[i].mode);
            train_t r = burst_train_ex(c[i].snr, bad, 1, (int)j, 3.0, (train_opt_t){ 0.996, at[j], c[i].r_db });
            if (r.r_held < 0.9) {
                snprintf(msg, sizeof msg, "mode %d, R %.0f s in: held %.0f %%; ", c[i].mode, at[j], 100.0 * r.r_held);
                strncat(acc, msg, sizeof acc - strlen(acc) - 1);
            }
        }
    be->close(ctx); ctx = be->open(MERCURY_MODE_MFSK);
    TEST_ASSERT_TRUE_MESSAGE(acc[0] == 0, acc);
}

/* ...and the burst right behind a lost one at a sample clock off by a few
 * tenths of a percent: its preamble starts P - 320 c symbols past the lost
 * one's postamble.  With the window's late edge at P - 1/2 symbols, none of
 * it was sensed from 0.3 % slow (#684 review). */
void test_mfsk_modem_carrier_on_a_burst_behind_a_lost_one_off_clock(void)
{
    static const int bad[2] = {1, 0};
    static const double clock[] = { 0.997, 1.003, 0.990 };
    char msg[96];
    for (size_t i = 0; i < sizeof clock / sizeof clock[0]; i++) {
        be->close(ctx); ctx = be->open(MERCURY_MODE_MFSK);
        train_t r = burst_train_ex(30.0, bad, 2, 0, 3.0, (train_opt_t){ clock[i], -1.0, 0.0 });
        snprintf(msg, sizeof msg, "clock x%.3f: sync over %.0f %% of the second burst",
                 clock[i], 100.0 * r.last_held);
        TEST_ASSERT_TRUE_MESSAGE(r.last_held >= 0.95, msg);
    }
}

/* The burst right behind another decodes as it does alone (#691).  A decode
 * emptied the whole window, and off the nominal clock a burst decodes only
 * once it is in at every ratio searched, by when the next one's preamble is
 * in the window too: it went with it, from 0.3 % off on MFSK500 and on the
 * floor.  Behind a failed burst the preamble search refined back
 * onto the failed one from a symbol past it, every look, and never reached
 * the next (MFSK500 at the nominal clock, the floor from 0.05 % slow). */
void test_mfsk_modem_decodes_the_burst_behind_another(void)
{
    static const struct { int mode; int first_bad; double clock; } c[] = {
        { MERCURY_MODE_MFSK,     0, 0.995 },
        { MERCURY_MODE_MFSK,     1, 0.999 },
        { MERCURY_MODE_MFSK_N32, 0, 0.997 },
        { MERCURY_MODE_MFSK_N32, 1, 1.0 },
    };
    char msg[96];
    for (size_t i = 0; i < sizeof c / sizeof c[0]; i++) {
        int bad[2] = { c[i].first_bad, 0 };
        be->close(ctx); ctx = be->open(c[i].mode);
        train_t r = burst_train_ex(30.0, bad, 2, 0, 3.0, (train_opt_t){ c[i].clock, -1.0, 0.0 });
        snprintf(msg, sizeof msg, "case %zu: the second burst did not decode (decoded mask %d)", i, r.decoded);
        TEST_ASSERT_TRUE_MESSAGE(r.decoded & 2, msg);
    }
    be->close(ctx); ctx = be->open(MERCURY_MODE_MFSK);
}

/* ...and behind one decoded on its postamble, its preamble lost: the
 * decoded burst is dropped from the window there too, and no further
 * (mfsk_rx_consume with ref -NPAY).  Covers that path (#701 review); built
 * this way it also passes on the code before #701. */
void test_mfsk_modem_decodes_the_burst_behind_a_postamble_decode(void)
{
    static const struct { int mode; double clock; } c[] = {
        { MERCURY_MODE_MFSK, 1.005 },
        { MERCURY_MODE_MFSK_N32, 0.997 },
    };
    static const int good[2] = { 0, 0 };
    char msg[96];
    for (size_t i = 0; i < sizeof c / sizeof c[0]; i++) {
        be->close(ctx); ctx = be->open(c[i].mode);
        train_t r = burst_train_ex(30.0, good, 2, 0, 3.0, (train_opt_t){ c[i].clock, -1.0, 0.0, 1 });
        snprintf(msg, sizeof msg, "case %zu: decoded mask %d, want both bursts", i, r.decoded);
        TEST_ASSERT_TRUE_MESSAGE((r.decoded & 3) == 3, msg);
    }
    be->close(ctx); ctx = be->open(MERCURY_MODE_MFSK);
}

/* Without a head there is no dial estimate from the preamble.
 * Recover from the shifted tail, reject a bad CRC and leave the
 * next burst intact in all cases. */
void test_mfsk_modem_shifted_tail_without_preamble(void)
{
    static const int modes[] = { MERCURY_MODE_MFSK, MERCURY_MODE_MFSK_N32,
                                 MERCURY_MODE_MFSK_SC, MERCURY_MODE_MFSK_N32_SC };
    for (size_t i = 0; i < sizeof modes / sizeof modes[0]; i++) {
        for (int sign = -1; sign <= 1; sign += 2) {
            for (int corrupt = 0; corrupt <= 1; corrupt++) {
                be->close(ctx);
                ctx = be->open(modes[i]);
                TEST_ASSERT_NOT_NULL(ctx);
                be->set_harq(ctx, corrupt);
                int bad[2] = { corrupt, 0 };
                train_opt_t opt = { .clock = 1.0 + sign * 0.0004,
                                    .r_at_s = -1.0, .no_pre0 = 1,
                                    .dial_hz = sign * 25.0 };
                train_t r = burst_train_ex(20.0, bad, 2, 0, 3.0, opt);
                char name[64];
                snprintf(name, sizeof name, "mode %d, shift %+.0f Hz, bad CRC %d",
                         modes[i], opt.dial_hz, corrupt);
                TEST_ASSERT_EQUAL_INT_MESSAGE(corrupt ? 2 : 3, r.decoded, name);
                TEST_ASSERT_EQUAL_INT_MESSAGE(corrupt ? 1 : 2, r.receipts, name);
            }
        }
    }
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_mfsk_modem_roundtrip);
    RUN_TEST(test_mfsk_modem_call_listener_changes_seed_mid_burst);
    RUN_TEST(test_mfsk_modem_fade_must_not_deliver_a_false_frame);
    RUN_TEST(test_mfsk_modem_every_geometry);
    RUN_TEST(test_mfsk_modem_short_connect_frames);
    RUN_TEST(test_mfsk_modem_reported_bandwidth_matches_emitted_spectrum);
    RUN_TEST(test_mfsk_modem_out_of_band_emission);
    RUN_TEST(test_mfsk_modem_decodes_next_burst_after_joining_midway);
    RUN_TEST(test_mfsk_modem_preamble_clipped_recovers_via_postamble);
    RUN_TEST(test_mfsk_modem_decodes_with_short_preroll);
    RUN_TEST(test_mfsk_modem_decodes_after_long_preroll);
    RUN_TEST(test_mfsk_modem_decodes_burst_in_continuous_audio);
    RUN_TEST(test_mfsk_modem_decodes_second_burst_after_window_wraps);
    RUN_TEST(test_mfsk_modem_decodes_burst_behind_a_failed_anchor);
    RUN_TEST(test_mfsk_modem_decodes_with_dial_offset);
    RUN_TEST(test_mfsk_modem_decodes_with_clock_error);
    RUN_TEST(test_mfsk_modem_decodes_burst_with_a_playback_gap);
    RUN_TEST(test_mfsk_modem_tx_does_not_clip);
    RUN_TEST(test_mfsk_modem_noise_no_false_decode);
    RUN_TEST(test_mfsk_modem_sync_while_burst_arrives);
    RUN_TEST(test_mfsk_modem_sync_soon_after_open);
    RUN_TEST(test_mfsk_modem_no_carrier_in_noise);
    RUN_TEST(test_mfsk_modem_unsync_drops_a_frame_cut_by_a_hop);
    RUN_TEST(test_mfsk_modem_no_carrier_after_a_decoded_frame);
    RUN_TEST(test_mfsk_modem_no_carrier_after_a_lost_frame);
    RUN_TEST(test_mfsk_modem_lost_tail_does_not_restart_sync);
    RUN_TEST(test_mfsk_modem_senses_a_burst_near_an_unsettled_tail);
    RUN_TEST(test_mfsk_modem_no_carrier_after_a_lost_frame_off_clock);
    RUN_TEST(test_mfsk_modem_senses_a_burst_inside_a_lost_one);
    RUN_TEST(test_mfsk_modem_senses_a_burst_just_after_a_released_phantom);
    RUN_TEST(test_mfsk_modem_carrier_on_a_burst_behind_a_lost_one);
    RUN_TEST(test_mfsk_modem_carrier_on_a_burst_inside_a_lost_one);
    RUN_TEST(test_mfsk_modem_holds_a_weak_burst_inside_a_lost_one);
    RUN_TEST(test_mfsk_modem_carrier_on_a_burst_behind_a_lost_one_off_clock);
    RUN_TEST(test_mfsk_modem_keeps_a_burst_inside_the_last_of_three);
    RUN_TEST(test_mfsk_modem_keeps_a_burst_behind_an_agc);
    RUN_TEST(test_mfsk_modem_decodes_the_burst_behind_another);
    RUN_TEST(test_mfsk_modem_decodes_the_burst_behind_a_postamble_decode);
    RUN_TEST(test_mfsk_modem_shifted_tail_without_preamble);
    RUN_TEST(test_mfsk_pattern_heard_at_the_offset_its_frames_measured);
    RUN_TEST(test_mfsk_pattern_heard_at_the_offset_every_geometry_measured);
    RUN_TEST(test_mfsk_modem_snr_reads_the_channel_at_every_geometry);
    RUN_TEST(test_mfsk_modem_in_frame_spread);
    return UNITY_END();
}
