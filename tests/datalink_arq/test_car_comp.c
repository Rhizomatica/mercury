/* tests/datalink_arq/test_car_comp.c -- the carousel's payload-compression
 * backend (car_comp.c, PPMd7, #506): a block is filled to its room whatever
 * the ratio, the two models stay equal whether a block went compressed or
 * stored, and a damaged block is refused, not delivered wrong. */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "unity.h"
#include "car_comp.h"

void setUp(void) {}
void tearDown(void) {}

#define ROOM 2299            /* one block's room past its tag at the top rungs */

static uint32_t rng = 12345;
static uint32_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng; }   /* xorshift32 */

/* English-like text: words from a common-word bag, ~2-6x for a model that
 * has seen a few KB of it. */
static size_t prose(uint8_t *out, size_t len)
{
    static const char *w[] = { "the", "of", "and", "to", "in", "a", "is", "that", "it", "was", "for",
                               "on", "are", "with", "as", "this", "be", "at", "have", "from", "message",
                               "station", "weather", "report", "grid", "relay" };
    size_t pos = 0;
    while (pos + 12 < len) {
        const char *s = w[rnd() % (sizeof w / sizeof *w)];
        size_t l = strlen(s);
        memcpy(out + pos, s, l); pos += l;
        out[pos++] = rnd() % 9 ? ' ' : '.';
    }
    return pos;
}

/* A block of @room through both models, as the data plane does: compressed or
 * stored, whichever carries more (car_comp_wins).  Returns the bytes the block
 * carried. */
static size_t send_room(void *enc, void *dec, const uint8_t *in, size_t avail, size_t room,
                        uint8_t *out, size_t *wire, bool *stored)
{
    uint8_t blk[ROOM + 16];
    size_t used = 0, raw = avail < room ? avail : room;
    size_t clen = car_comp_encode(enc, in, avail, blk, room, &used);
    TEST_ASSERT_TRUE(clen <= room);
    if (car_comp_wins(used, clen, raw)) {
        size_t n = car_comp_decode(dec, blk, clen, out, 0xFFFF);
        TEST_ASSERT_EQUAL_UINT(used, n);
        *wire = clen; *stored = false;
    } else {
        TEST_ASSERT_TRUE(used <= raw);
        car_comp_absorb(enc, in + used, raw - used);   /* the bytes the coder did not reach */
        used = raw;
        memcpy(out, in, used);               /* stored: the bytes as they came */
        car_comp_absorb(dec, in, used);      /* the receiver's model sees them */
        *wire = used; *stored = true;
    }
    TEST_ASSERT_EQUAL_MEMORY(in, out, used);
    return used;
}

static size_t send_block(void *enc, void *dec, const uint8_t *in, size_t avail,
                         uint8_t *out, size_t *wire, bool *stored)
{
    return send_room(enc, dec, in, avail, ROOM, out, wire, stored);
}

/* The block is filled: text comes out at its ratio, never past the room, and
 * every block of a long stream decodes to what went in. */
void test_text_fills_the_block_and_round_trips(void)
{
    static uint8_t text[40000], out[0x10000];
    size_t len = prose(text, sizeof text);
    void *enc = car_comp_open(), *dec = car_comp_open();
    TEST_ASSERT_NOT_NULL(enc); TEST_ASSERT_NOT_NULL(dec);
    size_t off = 0, blocks = 0, raw_total = 0, wire_total = 0;
    while (off < len) {
        size_t avail = len - off > 18432 ? 18432 : len - off, wire; bool stored;
        size_t used = send_block(enc, dec, text + off, avail, out, &wire, &stored);
        off += used; blocks++; raw_total += used; wire_total += wire;
        /* a block either took the whole queue or filled its room to within the
         * encoder's reserve (about 20 bytes: a symbol's worst case and the flush) */
        if (used < avail)
            TEST_ASSERT_TRUE_MESSAGE(wire + 32 >= ROOM, "a block that took less than the queue was not full");
    }
    TEST_ASSERT_TRUE_MESSAGE(raw_total > 2 * wire_total, "text did not compress");
    TEST_ASSERT_TRUE(blocks < 40);
    car_comp_free(enc); car_comp_free(dec);
}

/* Incompressible bytes: the block is stored, both models take what was stored,
 * and the next compressed block still
 * decodes (the case a model that carries across blocks must get right). */
void test_stored_blocks_keep_the_models_equal(void)
{
    static uint8_t data[30000], out[0x10000];
    size_t len = prose(data, sizeof data);
    for (size_t i = 8000; i < 14000; i++) data[i] = (uint8_t)rnd();      /* an attachment */
    for (size_t i = 21000; i < 22500; i++) data[i] = (uint8_t)rnd();
    void *enc = car_comp_open(), *dec = car_comp_open();
    size_t off = 0, nstored = 0, ncomp = 0;
    while (off < len) {
        size_t avail = len - off > 6000 ? 6000 : len - off, wire; bool stored;
        off += send_block(enc, dec, data + off, avail, out, &wire, &stored);
        if (stored) nstored++; else ncomp++;
    }
    TEST_ASSERT_TRUE(nstored > 0);
    TEST_ASSERT_TRUE(ncomp > 0);
    car_comp_free(enc); car_comp_free(dec);
}

/* No block is behind a plain one, whatever the data, the room and the queue: it
 * carries at least the bytes the room holds as they are, and takes no more of
 * it for the same bytes.  Text, random bytes, text with random bytes in it, and
 * bytes just short of random (7 bits in 8), which a coder hardly shrinks. */
void test_a_block_is_never_behind_a_plain_one(void)
{
    static const size_t rooms[] = { 3, 12, 24, 64, 183, 276, 700, ROOM };
    static uint8_t data[24000], out[0x10000];
    for (int kind = 0; kind < 4; kind++)
        for (size_t r = 0; r < sizeof rooms / sizeof *rooms; r++) {
            size_t len = prose(data, sizeof data), off = 0;
            for (size_t i = 0; i < len; i++)
                if (kind == 1 || (kind == 2 && i / 1500 % 2)) data[i] = (uint8_t)rnd();
                else if (kind == 3) data[i] = (uint8_t)(rnd() & 0x7F);
            if (rooms[r] < 100) len = 3000;
            void *enc = car_comp_open(), *dec = car_comp_open();
            while (off < len) {
                size_t avail = 1 + rnd() % 4000, wire; bool stored;
                if (avail > len - off) avail = len - off;
                size_t raw = avail < rooms[r] ? avail : rooms[r];
                size_t used = send_room(enc, dec, data + off, avail, rooms[r], out, &wire, &stored);
                TEST_ASSERT_TRUE_MESSAGE(used >= raw, "a block carried less than its room holds");
                TEST_ASSERT_TRUE_MESSAGE(used > raw || wire <= raw, "a block took more air than the bytes as they came");
                off += used;
            }
            car_comp_free(enc); car_comp_free(dec);
        }
}

/* Without the receiver's absorb the models drift and the next block decodes
 * wrong or not at all: the failure the absorb exists to prevent. */
void test_an_unabsorbed_stored_block_breaks_the_next_one(void)
{
    static uint8_t data[20000], out[0x10000];
    prose(data, sizeof data);
    for (size_t i = 0; i < 3000; i++) data[i] = (uint8_t)rnd();
    void *enc = car_comp_open(), *dec = car_comp_open();
    uint8_t blk[ROOM + 16];
    size_t used = 0, clen = car_comp_encode(enc, data, 2500, blk, ROOM, &used);
    TEST_ASSERT_FALSE(clen && clen < used);                      /* stored */
    /* the receiver forgets to absorb ... */
    clen = car_comp_encode(enc, data + used, 6000, blk, ROOM, &used);
    TEST_ASSERT_TRUE(clen && clen < used);                       /* ... the next one compressed */
    size_t n = car_comp_decode(dec, blk, clen, out, 0xFFFF);
    TEST_ASSERT_TRUE(n == (size_t)-1 || memcmp(out, data + 2500, n) != 0 || n != used);
    car_comp_free(enc); car_comp_free(dec);
}

/* The room is never exceeded, at any room: a small floor block, a tiny one. */
void test_the_room_is_never_exceeded(void)
{
    static uint8_t text[8000], enc_buf[4096], out[0x10000];
    size_t len = prose(text, sizeof text);
    static const size_t rooms[] = { 276, 100, 64, 24, 12, 8, 6, 4, 3 };
    for (size_t r = 0; r < sizeof rooms / sizeof *rooms; r++) {
        void *enc = car_comp_open(), *dec = car_comp_open();
        size_t off = 0;
        for (int blk = 0; blk < 200 && off < len; blk++) {
            size_t used = 0;
            size_t clen = car_comp_encode(enc, text + off, len - off, enc_buf, rooms[r], &used);
            if (!used) { TEST_ASSERT_EQUAL_UINT(0, clen); break; }
            TEST_ASSERT_TRUE(clen <= rooms[r]);
            if (clen && clen < used) {
                TEST_ASSERT_EQUAL_UINT(used, car_comp_decode(dec, enc_buf, clen, out, 0xFFFF));
                TEST_ASSERT_EQUAL_MEMORY(text + off, out, used);
            } else {
                TEST_ASSERT_TRUE(used <= rooms[r]);
                car_comp_absorb(dec, text + off, used);
            }
            off += used;
        }
        car_comp_free(enc); car_comp_free(dec);
    }
}

/* The worst case for the output of one symbol: a byte new in a deep context
 * codes an escape per order down to the root before it is coded itself.  Data
 * built to do that -- a stretch that trains order-6 contexts on a few symbols,
 * then bytes none of them has seen -- at every room from 20 to 400: the encoder
 * never overruns.  A regression guard, not a reproduction: the most one symbol
 * has been seen to add is 3 bytes (long runs, then new bytes), which the old
 * reserve of 2 shifts plus a spare byte also covered, so this passes with it
 * too.  The reserve is now the proven-safe per-step bound anyway (#803 review). */
void test_escapes_never_overrun_the_room(void)
{
    static uint8_t data[30000], out[0x10000], enc_buf[4096];
    for (int pattern = 0; pattern < 4; pattern++) {
        size_t n = 0;
        while (n < sizeof data) {
            size_t run = 200 + rnd() % 600;
            for (size_t i = 0; i < run && n < sizeof data; i++)    /* train a few symbols deep */
                data[n++] = (uint8_t)("abcab"[(pattern + i) % 5] + (pattern == 2 ? i % 3 : 0));
            size_t rare = 1 + rnd() % 12;
            for (size_t i = 0; i < rare && n < sizeof data; i++)   /* then bytes it has not seen */
                data[n++] = (uint8_t)(pattern == 3 ? (rnd() % 256) : (128 + rnd() % 128));
        }
        for (size_t room = 20; room <= 400; room += 7) {
            void *enc = car_comp_open(), *dec = car_comp_open();
            size_t off = 0;
            for (int blk = 0; blk < 400 && off < n; blk++) {
                size_t used = 0;
                size_t clen = car_comp_encode(enc, data + off, n - off, enc_buf, room, &used);
                TEST_ASSERT_TRUE_MESSAGE(clen != (size_t)-1, "the encoder overran its room");
                TEST_ASSERT_TRUE(clen <= room);
                if (!used) break;
                if (clen && clen < used) {
                    TEST_ASSERT_EQUAL_UINT(used, car_comp_decode(dec, enc_buf, clen, out, 0xFFFF));
                    TEST_ASSERT_EQUAL_MEMORY(data + off, out, used);
                } else {
                    car_comp_absorb(dec, data + off, used);
                }
                off += used;
            }
            car_comp_free(enc); car_comp_free(dec);
        }
    }
}

/* Damaged blocks are refused or at worst decode to something else of the same
 * length (the block check above the codec catches that); they never write past
 * app_max and never hang. */
void test_a_damaged_block_is_refused_or_bounded(void)
{
    static uint8_t text[6000], out[0x10000];
    size_t len = prose(text, sizeof text);
    void *enc = car_comp_open();
    uint8_t blk[ROOM + 16];
    size_t used = 0, clen = car_comp_encode(enc, text, len, blk, ROOM, &used);
    TEST_ASSERT_TRUE(clen && clen < used);
    TEST_ASSERT_EQUAL_UINT((size_t)-1, car_comp_decode(NULL, blk, clen, out, 0xFFFF));
    for (size_t cut = 0; cut < 2; cut++) {     /* shorter than the length prefix */
        void *dec = car_comp_open();
        TEST_ASSERT_EQUAL_UINT((size_t)-1, car_comp_decode(dec, blk, cut, out, 0xFFFF));
        car_comp_free(dec);
    }
    void *dec = car_comp_open();
    TEST_ASSERT_EQUAL_UINT((size_t)-1, car_comp_decode(dec, blk, clen, out, used - 1));   /* app_max too small */
    car_comp_free(dec);
    for (int t = 0; t < 200; t++) {
        uint8_t bad[ROOM + 16];
        memcpy(bad, blk, clen);
        bad[2 + rnd() % (clen - 2)] ^= (uint8_t)(1u << (rnd() % 8));
        dec = car_comp_open();
        size_t n = car_comp_decode(dec, bad, clen, out, 0xFFFF);
        TEST_ASSERT_TRUE(n == (size_t)-1 || n == used);
        car_comp_free(dec);
    }
    car_comp_free(enc);
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_text_fills_the_block_and_round_trips);
    RUN_TEST(test_stored_blocks_keep_the_models_equal);
    RUN_TEST(test_a_block_is_never_behind_a_plain_one);
    RUN_TEST(test_an_unabsorbed_stored_block_breaks_the_next_one);
    RUN_TEST(test_the_room_is_never_exceeded);
    RUN_TEST(test_escapes_never_overrun_the_room);
    RUN_TEST(test_a_damaged_block_is_refused_or_bounded);
    return UNITY_END();
}
