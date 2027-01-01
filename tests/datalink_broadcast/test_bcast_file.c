/* Tests for datalink_broadcast/bcast_file.c
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * The frames this produces are consumed by hermes-broadcast's receiver on
 * another station, so the property that matters is not "the encoder ran" but
 * "a receiver implementing that wire format recovers the file byte-for-byte".
 * So the decode side here is written from the RECEIVER's point of view --
 * parsing the reduced OTI and tag exactly as receiver.c does -- rather than by
 * calling back into our own encoder's helpers.  If the layout drifts, this
 * fails instead of quietly agreeing with itself.
 */
#include "unity.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "bcast_file.h"
#include "bcast_modes.h"
#include "bcast_aead.h"
#include "raptorq/include/nanorq.h"
#include "raptorq/include/nanorq_io.h"

void setUp(void) {}
void tearDown(void) {}

/* A directory of this run's own (main), so concurrent suites share no file.
 * The name inside it is fixed: the bundle carries it, and tests check it. */
static char tmp_dir[] = "/tmp/.mercury_bcast_XXXXXX";
static char TMP[sizeof(tmp_dir) + sizeof("/.mercury_bcast_test.bin")];
static char TMP_OUT[sizeof(tmp_dir) + sizeof("/.mercury_bcast_out.bin")];

static void write_file(const char *path, size_t n, unsigned seed)
{
    FILE *f = fopen(path, "wb");
    TEST_ASSERT_NOT_NULL(f);
    srand(seed);
    for (size_t i = 0; i < n; i++) fputc(rand() & 0xff, f);
    fclose(f);
}

/* ---- receiver-side parsing, mirroring hermes-broadcast/receiver.c ---- */
/* Offsets are daemon.c's: config body at [1..8], tag at [9..11], symbol at 12. */
static uint64_t rx_oti_common(const uint8_t *p)
{
    uint64_t c = 0;
    c |= (uint64_t)(p[1] & 0xff) << 24;
    c |= (uint64_t)(p[2] & 0xff) << 32;
    c |= (uint64_t)(p[3] & 0xff) << 40;
    c |= p[4] & 0xff;
    c |= (uint64_t)(p[5] & 0xff) << 8;
    return c;
}
static uint32_t rx_oti_scheme(const uint8_t *p)
{
    uint32_t s = 0;
    s |= (uint32_t)(p[6] & 0xff) << 24;
    s |= (uint32_t)(p[7] & 0xff) << 8;
    s |= (uint32_t)(p[8] & 0xff) << 16;
    s |= 1;
    return s;
}
static uint8_t frame_type(const uint8_t *f)
{
    return (uint8_t)((f[0] >> BCAST_PACKET_TYPE_SHIFT) & BCAST_PACKET_TYPE_MASK);
}
static uint8_t frame_session(const uint8_t *f)
{
    return (uint8_t)(f[0] & BCAST_FRAME_EXT_MASK);
}

/* Drive a whole transfer through a lossy channel and require the file back.
 *
 * loss_pct is applied pseudo-randomly.  See
 * test_periodic_loss_does_not_starve_a_block for why periodic loss is also
 * tested separately. */
static void transfer_case(size_t nbytes, int mode, int loss_pct, unsigned seed)
{
    char err[160] = {0};
    write_file(TMP, nbytes, seed);
    srand(seed * 7919u + 13u);   /* loss pattern, independent of the payload */

    bcast_file_tx_t *tx = bcast_file_tx_open(TMP, mode, 0 /* endless */, 0, err, sizeof(err));
    TEST_ASSERT_NOT_NULL_MESSAGE(tx, err);

    int fs = bcast_file_tx_frame_size(tx);
    TEST_ASSERT_EQUAL_INT(bcast_file_mode_frame_size(mode), fs);

    uint8_t *frame = malloc((size_t)fs);
    uint8_t *src = malloc(nbytes);
    FILE *f = fopen(TMP, "rb"); TEST_ASSERT_EQUAL_size_t(nbytes, fread(src, 1, nbytes, f)); fclose(f);

    /* The transfer carries the bundle, which is longer than the file. */
    size_t bundle_len = 0;
    uint8_t *ref = bcast_bundle_build(TMP, &bundle_len, err, sizeof(err));
    TEST_ASSERT_NOT_NULL_MESSAGE(ref, err);
    free(ref);
    size_t outsz = bundle_len;
    uint8_t *out = malloc(outsz);

    nanorq *dec = NULL;
    struct ioctx *rio = NULL;
    const char *outf = TMP_OUT;
    int sent = 0, done = 0;

    for (int i = 0; i < 400000 && !done; i++)
    {
        int n = bcast_file_tx_next(tx, frame, (size_t)fs);
        TEST_ASSERT_EQUAL_INT(fs, n);   /* endless: never returns 0 */
        sent++;
        if (loss_pct > 0 && (rand() % 100) < loss_pct) continue;   /* channel loss */

        TEST_ASSERT_EQUAL_UINT8(BCAST_PACKET_RQ_CONFIG, frame_type(frame));

        /* Every frame carries the OTI, so the receiver can start on any of
         * them -- including the very first one it hears. */
        if (!dec)
        {
            dec = nanorq_decoder_new(rx_oti_common(frame), rx_oti_scheme(frame));
            TEST_ASSERT_NOT_NULL_MESSAGE(dec, "decoder rejected the frame's OTI");
            TEST_ASSERT_EQUAL_size_t(outsz, nanorq_transfer_length(dec));
            rio = ioctx_from_file(outf, 0);
            TEST_ASSERT_NOT_NULL(rio);
        }

        const uint8_t *tagp = frame + 1 + BCAST_CONFIG_BODY_SIZE;
        uint32_t tag = ((uint32_t)tagp[0] << 24) | tagp[1] | ((uint32_t)tagp[2] << 8);
        nanorq_decoder_add_symbol(dec, frame + BCAST_FRAME_OVERHEAD, tag, rio);

        done = 1;
        for (int b = 0; b < nanorq_blocks(dec); b++)
            if (!nanorq_repair_block(dec, rio, b)) { done = 0; break; }
    }
    TEST_ASSERT_TRUE_MESSAGE(done, "receiver never decoded the file");

    rio->destroy(rio);
    f = fopen(outf, "rb");
    TEST_ASSERT_NOT_NULL(f);
    TEST_ASSERT_EQUAL_size_t(outsz, fread(out, 1, outsz, f));
    fclose(f);
    /* What came back is the bundle, so unwrap it the way a receiver does and
     * require BOTH the original name and the original bytes. */
    char gotname[BCAST_BUNDLE_NAME_MAX + 1] = {0};
    const uint8_t *payload = NULL;
    size_t paylen = 0;
    TEST_ASSERT_EQUAL_INT_MESSAGE(0,
        bcast_bundle_parse(out, (size_t)outsz, gotname, sizeof(gotname), &payload, &paylen),
        "recovered data is not a valid bundle");
    TEST_ASSERT_EQUAL_STRING(".mercury_bcast_test.bin", gotname);
    TEST_ASSERT_EQUAL_size_t(nbytes, paylen);
    TEST_ASSERT_EQUAL_MEMORY_MESSAGE(src, payload, nbytes, "recovered file differs");

    nanorq_free(dec);
    bcast_file_tx_close(tx);
    free(frame); free(src); free(out);
    remove(TMP); remove(outf);
}

void test_clean_channel_recovers_the_file(void)      { transfer_case(20000, 0,  0, 1); }
void test_lossy_channel_recovers_the_file(void)      { transfer_case(20000, 0, 20, 2); }
/* DATAC4 (mode 3), not DATAC16 (8): with a fixed 41-byte symbol the most
 * robust rung that can carry a whole symbol is DATAC4.  See
 * BCAST_SYMBOL_SIZE_MIN for why that floor was chosen. */
void test_small_robust_mode_recovers_the_file(void)  { transfer_case(1500,  3, 25, 3); }
void test_fast_mode_recovers_the_file(void)          { transfer_case(60000, 10, 30, 4); }

/* A receiver that tunes in late must still be able to start.  With the joint
 * frame that is not "the config is repeated often enough" but the stronger
 * property that EVERY frame carries it -- so this checks the OTI can be read
 * out of an arbitrary later frame, not just the first. */
void test_every_frame_is_self_describing(void)
{
    char err[160] = {0};
    write_file(TMP, 8000, 7);
    bcast_file_tx_t *tx = bcast_file_tx_open(TMP, 0, 0, 0, err, sizeof(err));
    TEST_ASSERT_NOT_NULL_MESSAGE(tx, err);
    int fs = bcast_file_tx_frame_size(tx);
    uint8_t *frame = malloc((size_t)fs);

    size_t bytes; int blocks;
    bcast_file_tx_source(tx, &bytes, &blocks);
    TEST_ASSERT_TRUE(bytes > 8000);  /* the bundle, not the bare file */

    uint8_t session = 0;
    for (int i = 0; i < 3 * blocks + 2; i++)
    {
        TEST_ASSERT_EQUAL_INT(fs, bcast_file_tx_next(tx, frame, (size_t)fs));
        TEST_ASSERT_EQUAL_UINT8(BCAST_PACKET_RQ_CONFIG, frame_type(frame));

        /* the OTI in THIS frame must describe the file on its own */
        nanorq *d = nanorq_decoder_new(rx_oti_common(frame), rx_oti_scheme(frame));
        TEST_ASSERT_NOT_NULL(d);
        TEST_ASSERT_TRUE(nanorq_transfer_length(d) > 8000); /* file + bundle header */
        nanorq_free(d);

        /* and the session id must be stable across the whole file */
        if (i == 0) { session = frame_session(frame); TEST_ASSERT_NOT_EQUAL_UINT8(0, session); }
        else TEST_ASSERT_EQUAL_UINT8(session, frame_session(frame));
    }

    free(frame);
    bcast_file_tx_close(tx);
    remove(TMP);
}

/* A bounded run must stop on its own; an endless one must not. */
void test_cycle_budget_is_honoured(void)
{
    char err[160] = {0};
    write_file(TMP, 8000, 9);

    bcast_file_tx_t *tx = bcast_file_tx_open(TMP, 0, 2, 0, err, sizeof(err));
    TEST_ASSERT_NOT_NULL_MESSAGE(tx, err);
    int fs = bcast_file_tx_frame_size(tx);
    uint8_t *frame = malloc((size_t)fs);
    size_t bytes; int blocks;
    bcast_file_tx_source(tx, &bytes, &blocks);

    int n = 0;
    while (bcast_file_tx_next(tx, frame, (size_t)fs) > 0) { n++; TEST_ASSERT_LESS_THAN_INT(10000, n); }
    TEST_ASSERT_EQUAL_INT(2 * blocks, n);

    int cyc, tot; uint64_t sentf;
    bcast_file_tx_stats(tx, &cyc, &tot, &sentf);
    TEST_ASSERT_EQUAL_INT(2, cyc);
    TEST_ASSERT_EQUAL_INT(2, tot);
    TEST_ASSERT_EQUAL_UINT64((uint64_t)n, sentf);
    bcast_file_tx_close(tx);

    /* endless: still going long after a bounded run would have stopped */
    tx = bcast_file_tx_open(TMP, 0, 0, 0, err, sizeof(err));
    TEST_ASSERT_NOT_NULL(tx);
    for (int i = 0; i < 5 * blocks; i++)
        TEST_ASSERT_EQUAL_INT(fs, bcast_file_tx_next(tx, frame, (size_t)fs));
    bcast_file_tx_close(tx);

    free(frame);
    remove(TMP);
}

void test_oversized_file_is_refused(void)
{
    char err[160] = {0};
    write_file(TMP, BCAST_FILE_MAX_BYTES + 1, 11);
    TEST_ASSERT_NULL(bcast_file_tx_open(TMP, 0, 1, 0, err, sizeof(err)));
    TEST_ASSERT_NOT_NULL(strstr(err, "limit"));
    remove(TMP);
}

void test_empty_and_missing_files_are_refused(void)
{
    char err[160] = {0};
    FILE *f = fopen(TMP, "wb"); fclose(f);          /* zero bytes */
    TEST_ASSERT_NULL(bcast_file_tx_open(TMP, 0, 1, 0, err, sizeof(err)));
    TEST_ASSERT_NOT_NULL(strstr(err, "empty"));
    remove(TMP);
    TEST_ASSERT_NULL(bcast_file_tx_open("/nonexistent/nope", 0, 1, 0, err, sizeof(err)));
}

/* A mode that cannot carry one whole fixed-size symbol is refused, and the
 * refusal says what the shortfall is.  DATAC14 (3 B) cannot even hold the
 * framing; DATAC15 (30 B) holds the framing but not a 41-byte symbol, and used
 * to be usable back when the symbol shrank to fit the mode. */
void test_modes_too_small_for_broadcast_are_refused(void)
{
    char err[160] = {0};
    write_file(TMP, 4000, 13);

    TEST_ASSERT_FALSE(bcast_file_mode_usable(5));      /* DATAC14, 3 B  */
    TEST_ASSERT_NULL(bcast_file_tx_open(TMP, 5, 1, 0, err, sizeof(err)));
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(err, "needs"), err);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(err, "symbol"), err);

    TEST_ASSERT_FALSE(bcast_file_mode_usable(7));      /* DATAC15, 30 B */
    TEST_ASSERT_NULL(bcast_file_tx_open(TMP, 7, 1, 0, err, sizeof(err)));

    TEST_ASSERT_NULL(bcast_file_tx_open(TMP, 11, 1, 0, err, sizeof(err)));
    TEST_ASSERT_NULL(bcast_file_tx_open(TMP, -1, 1, 0, err, sizeof(err)));
    remove(TMP);
}


/* ---- fixed symbol size, and what it costs ---- */

/* The symbol size must not depend on the mode.
 *
 * This is the whole point of the fixed T: a RaptorQ symbol collected from one
 * mode has to be usable for the same object when it arrives on another, which
 * is what makes a mode change free and an interleaved carousel possible.  If
 * T ever goes back to being frame-derived, every one of those properties dies
 * quietly and only this test notices.
 *
 * It also pins the cost.  At T=41 the most robust mode that can carry a whole
 * symbol is DATAC4, so FSK_LDPC (30 B) and DATAC15 (30 B) drop out of
 * broadcast -- they used to be usable with an 18-byte symbol.  That is a
 * deliberate trade: keeping them would mean T<=17 and 84% payload efficiency
 * at QAM16C2 instead of 98%. */
void test_symbol_size_is_fixed_across_modes(void)
{
    struct { int mode; const char *name; int syms; } expect[] = {
        { 0,  "DATAC1",   12 },
        { 1,  "DATAC3",    2 },
        { 2,  "DATAC0",    0 },
        { 3,  "DATAC4",    1 },
        { 4,  "DATAC13",   0 },
        { 5,  "DATAC14",   0 },
        { 6,  "FSK_LDPC",  0 },   /* was usable with a tiny symbol; now not */
        { 7,  "DATAC15",   0 },   /* likewise */
        { 8,  "DATAC16",   0 },
        { 9,  "DATAC17",  28 },
        { 10, "QAM16C2",  28 },   /* 1183 B since its 36-carrier geometry */
    };
    for (unsigned i = 0; i < sizeof(expect) / sizeof(expect[0]); i++)
    {
        char msg[96];
        snprintf(msg, sizeof(msg), "%s symbols per frame", expect[i].name);
        TEST_ASSERT_EQUAL_INT_MESSAGE(expect[i].syms,
                                      bcast_file_mode_symbols(expect[i].mode), msg);
        snprintf(msg, sizeof(msg), "%s usability", expect[i].name);
        TEST_ASSERT_EQUAL_INT_MESSAGE(expect[i].syms > 0,
                                      bcast_file_mode_usable(expect[i].mode) != 0, msg);
    }
}

/* Symbols collected from DIFFERENT modes must decode ONE object.
 *
 * The property every other benefit rests on.  A carousel can interleave a fast
 * mode and a robust one, and a receiver that decodes only some of each still
 * completes -- fast for good signal, slow for bad, one transmission serving
 * both.  It also means a mode change costs nothing.
 *
 * The test feeds a decoder alternate frames from a QAM16C2 sender and a DATAC4
 * sender for the same file, giving each decoder only half the frames of each,
 * and requires completion.  Neither sender's frames alone are enough here.
 */
/* The fixed symbol size makes a symbol mode-INDEPENDENT: two senders on wildly
 * different modes describe the same object with the same T and the same OTI, so
 * their symbols are interchangeable as far as RaptorQ is concerned.  That is the
 * property the whole change exists to create, and it is what a future
 * interleaved carousel would stand on.
 *
 * It is NOT the same thing as the receiver accepting a mixed carousel today, and
 * this test pins both halves so the difference cannot be misread.  An earlier
 * version of this test fed a mode-10 receiver alternating mode-10 and mode-3
 * frames and asserted the object completed -- it did, but purely from the
 * mode-10 frames: the mode-3 frames were silently ignored by the frame-size
 * gate, so the test proved nothing it claimed.  Measured: 500 mode-3 frames
 * into a mode-10 receiver produced 0 accepted, 500 ignored.
 *
 * So: assert the symbol-level interchangeability directly, and assert that the
 * receiver still takes exactly one mode.  When somebody enables interleaving,
 * the second half of this test is the thing that should start failing, and it
 * names what to relax. */
void test_symbol_is_mode_independent_but_rx_takes_one_mode(void)
{
    const size_t bytes = 3000;
    write_file(TMP, bytes, 91);

    char err[160] = {0};
    /* Same file, same session id, so both senders describe the same object. */
    bcast_file_tx_t *fast = bcast_file_tx_open(TMP, 10, 0, 7, err, sizeof(err));
    TEST_ASSERT_NOT_NULL_MESSAGE(fast, err);
    bcast_file_tx_t *slow = bcast_file_tx_open(TMP, 3, 0, 7, err, sizeof(err));
    TEST_ASSERT_NOT_NULL_MESSAGE(slow, err);

    /* Half one: the symbol is mode-independent.  Same T ... */
    TEST_ASSERT_EQUAL_UINT32(BCAST_SYMBOL_SIZE_MIN,
                             (uint32_t)bcast_file_tx_symbol_size(fast));
    TEST_ASSERT_EQUAL_UINT32((uint32_t)bcast_file_tx_symbol_size(fast),
                             (uint32_t)bcast_file_tx_symbol_size(slow));

    uint8_t ffast[BCAST_FILE_MAX_FRAME], fslow[BCAST_FILE_MAX_FRAME];
    int nfast = bcast_file_tx_next(fast, ffast, sizeof(ffast));
    int nslow = bcast_file_tx_next(slow, fslow, sizeof(fslow));
    TEST_ASSERT_GREATER_THAN(0, nfast);
    TEST_ASSERT_GREATER_THAN(0, nslow);
    TEST_ASSERT_NOT_EQUAL(nfast, nslow);   /* genuinely different modes */

    /* ... and the same OTI, bytes 1..8, so a decoder built from either one's
     * configuration could consume the other's symbols. */
    TEST_ASSERT_EQUAL_UINT8_ARRAY(ffast + 1, fslow + 1, BCAST_CONFIG_BODY_SIZE);

    /* Half two: the receiver nonetheless takes one mode only.  Feed a mode-10
     * receiver nothing but mode-3 frames; every one must be ignored, and the
     * object must not complete. */
    char dir[] = "/tmp/.mercury_bcast_mixmodeXXXXXX";
    TEST_ASSERT_NOT_NULL(mkdtemp(dir));
    bcast_file_rx_t *rx = bcast_file_rx_open(10, dir, err, sizeof(err));
    TEST_ASSERT_NOT_NULL_MESSAGE(rx, err);

    int accepted = 0;
    for (int i = 0; i < 300; i++)
    {
        int n = bcast_file_tx_next(slow, fslow, sizeof(fslow));
        if (n <= 0) break;
        if (bcast_file_rx_frame(rx, fslow, (size_t)n) != BCAST_RX_IGNORED)
            accepted++;
    }
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, accepted,
        "receiver accepted another mode's frame: interleaving may now be live, "
        "in which case this expectation is what needs updating");

    /* And its own mode still completes, so the rejection above is the size
     * gate and not a broken receiver. */
    int done = 0;
    for (int i = 0; i < 400 && !done; i++)
    {
        int n = bcast_file_tx_next(fast, ffast, sizeof(ffast));
        if (n <= 0) break;
        if (bcast_file_rx_frame(rx, ffast, (size_t)n) == BCAST_RX_COMPLETE)
            done = 1;
    }
    TEST_ASSERT_TRUE_MESSAGE(done, "configured mode failed to complete the object");

    bcast_file_tx_close(fast);
    bcast_file_tx_close(slow);
    bcast_file_rx_close(rx);
    remove(TMP);
}

/* ---- the bundle itself ---- */

void test_bundle_round_trips_name_and_contents(void)
{
    char err[160] = {0};
    write_file(TMP, 777, 21);

    size_t len = 0;
    uint8_t *b = bcast_bundle_build(TMP, &len, err, sizeof(err));
    TEST_ASSERT_NOT_NULL_MESSAGE(b, err);

    /* Layout is mercury-connector's: LE size, then "name\n", then contents. */
    uint32_t body = (uint32_t)b[0] | ((uint32_t)b[1] << 8) |
                    ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
    TEST_ASSERT_EQUAL_UINT32((uint32_t)(len - 4), body);

    char name[BCAST_BUNDLE_NAME_MAX + 1] = {0};
    const uint8_t *pay = NULL; size_t paylen = 0;
    TEST_ASSERT_EQUAL_INT(0, bcast_bundle_parse(b, len, name, sizeof(name), &pay, &paylen));
    TEST_ASSERT_EQUAL_STRING(".mercury_bcast_test.bin", name);
    TEST_ASSERT_EQUAL_size_t(777, paylen);

    uint8_t *src = malloc(777);
    FILE *f = fopen(TMP, "rb"); TEST_ASSERT_EQUAL_size_t(777, fread(src, 1, 777, f)); fclose(f);
    TEST_ASSERT_EQUAL_MEMORY(src, pay, 777);

    free(src); free(b);
    remove(TMP);
}

/* Only the basename travels, so a receiver cannot be steered out of its
 * directory by the sender's path. */
void test_bundle_sends_only_the_basename(void)
{
    char err[160] = {0};
    write_file(TMP, 32, 22);
    size_t len = 0;
    uint8_t *b = bcast_bundle_build(TMP, &len, err, sizeof(err));
    TEST_ASSERT_NOT_NULL_MESSAGE(b, err);
    char name[BCAST_BUNDLE_NAME_MAX + 1] = {0};
    TEST_ASSERT_EQUAL_INT(0, bcast_bundle_parse(b, len, name, sizeof(name), NULL, NULL));
    TEST_ASSERT_EQUAL_STRING(".mercury_bcast_test.bin", name);
    TEST_ASSERT_NULL(strchr(name, '/'));
    free(b);
    remove(TMP);
}

/* A bundle arriving off the air is untrusted input.  Malformed ones must be
 * rejected, and a name that would escape the download directory must never be
 * handed back to the caller. */
void test_bundle_parse_rejects_malformed_and_hostile_input(void)
{
    char name[BCAST_BUNDLE_NAME_MAX + 1];
    uint8_t buf[64];

    TEST_ASSERT_EQUAL_INT(-1, bcast_bundle_parse(NULL, 32, name, sizeof(name), NULL, NULL));
    TEST_ASSERT_EQUAL_INT(-1, bcast_bundle_parse(buf, 3, name, sizeof(name), NULL, NULL));

    /* size field disagrees with the buffer */
    memset(buf, 0, sizeof(buf));
    buf[0] = 99; memcpy(buf + 4, "a\nxy", 4);
    TEST_ASSERT_EQUAL_INT(-1, bcast_bundle_parse(buf, 8, name, sizeof(name), NULL, NULL));

    /* no '\n' terminator anywhere */
    memset(buf, 'A', sizeof(buf));
    buf[0] = 12; buf[1] = buf[2] = buf[3] = 0;
    TEST_ASSERT_EQUAL_INT(-1, bcast_bundle_parse(buf, 16, name, sizeof(name), NULL, NULL));

    /* empty name */
    memset(buf, 0, sizeof(buf));
    buf[0] = 5; memcpy(buf + 4, "\nabcd", 5);
    TEST_ASSERT_EQUAL_INT(-1, bcast_bundle_parse(buf, 9, name, sizeof(name), NULL, NULL));

    /* path traversal, in both separator flavours, and the dot names */
    const char *hostile[] = { "../etc/passwd", "/etc/passwd", "..\\windows", "..", "." };
    for (unsigned i = 0; i < sizeof(hostile)/sizeof(hostile[0]); i++)
    {
        size_t n = strlen(hostile[i]);
        size_t body = n + 1 + 2;
        memset(buf, 0, sizeof(buf));
        buf[0] = (uint8_t)(body & 0xff); buf[1] = (uint8_t)(body >> 8);
        memcpy(buf + 4, hostile[i], n);
        buf[4 + n] = '\n';
        buf[4 + n + 1] = 'h'; buf[4 + n + 2] = 'i';
        TEST_ASSERT_EQUAL_INT_MESSAGE(-1,
            bcast_bundle_parse(buf, 4 + body, name, sizeof(name), NULL, NULL),
            hostile[i]);
    }
}

/* The name is a path in the receive directory, and it comes off the air: nothing that a
 * Windows receiver would read as a drive, a stream or a device, and no control character.
 * Names that only look like them (COM10, console, a leading dot) stay allowed. */
static void assert_bytes_in_file(const char *path, const uint8_t *want, size_t n)
{
    uint8_t *b = malloc(n);
    FILE *f = fopen(path, "rb");
    TEST_ASSERT_NOT_NULL(f);
    TEST_ASSERT_EQUAL_size_t(n, fread(b, 1, n, f));
    fclose(f);
    TEST_ASSERT_EQUAL_MEMORY(want, b, n);
    free(b);
}

void test_bundle_parse_rejects_names_a_windows_receiver_would_misread(void)
{
    static const char *bad[] = { "C:x", "a:b", "file.txt:stream", "CON", "nul", "Aux.txt",
                                 "PRN.tar.gz", "com1", "LPT9.x", "CON .txt", "a\x01b", "tab\there",
                                 "del\x7f" };
    static const char *good[] = { "COM10", "console", "com0", "lpt", "COMx", ".profile", "a.b.c",
                                  "msg.txt", "CONFIG" };
    char name[BCAST_BUNDLE_NAME_MAX + 1];
    uint8_t buf[320];
    for (int pass = 0; pass < 2; pass++)
    {
        unsigned cnt = pass ? sizeof(good) / sizeof(good[0]) : sizeof(bad) / sizeof(bad[0]);
        for (unsigned i = 0; i < cnt; i++)
        {
            const char *nm = pass ? good[i] : bad[i];
            size_t n = strlen(nm), body = n + 1 + 2;
            memset(buf, 0, sizeof(buf));
            buf[0] = (uint8_t)(body & 0xff); buf[1] = (uint8_t)(body >> 8);
            memcpy(buf + 4, nm, n);
            buf[4 + n] = '\n';
            buf[4 + n + 1] = 'h'; buf[4 + n + 2] = 'i';
            int rc = bcast_bundle_parse(buf, 4 + body, name, sizeof(name), NULL, NULL);
            TEST_ASSERT_EQUAL_INT_MESSAGE(pass ? 0 : -1, rc, nm);
            /* the sender refuses what the receiver would */
            char err[96];
            size_t ol = 0;
            uint8_t *b = bcast_bundle_build_mem(nm, (const uint8_t *)"hi", 2, &ol, err, sizeof(err));
            TEST_ASSERT_EQUAL_INT_MESSAGE(pass ? 1 : 0, b != NULL, nm);
            free(b);
        }
    }
}

/* A second transmission under a name already received does not replace the first file. */
void test_a_file_received_twice_under_one_name_keeps_both(void)
{
    char err[192] = {0};
    const size_t N = 2000;
    uint8_t *d1 = malloc(N), *d2 = malloc(N);
    for (size_t i = 0; i < N; i++) { d1[i] = (uint8_t)(i * 7 + 3); d2[i] = (uint8_t)(i * 5 + 1); }
    char dir[] = "/tmp/.mercury_bcast_dupdirXXXXXX";
    TEST_ASSERT_NOT_NULL(mkdtemp(dir));
    bcast_file_rx_t *rx = bcast_file_rx_open(0, dir, err, sizeof(err));
    TEST_ASSERT_NOT_NULL_MESSAGE(rx, err);
    char path1[600], path2[600], name2[300];
    uint8_t *src[2] = { d1, d2 };
    for (int round = 0; round < 2; round++)
    {
        bcast_file_tx_t *tx = bcast_file_tx_open_mem("same.txt", src[round], N, 0, 0, 0, err, sizeof(err));
        TEST_ASSERT_NOT_NULL_MESSAGE(tx, err);
        int fs = bcast_file_tx_frame_size(tx);
        uint8_t *frame = malloc((size_t)fs);
        int done = 0;
        for (int i = 0; i < 5000 && !done; i++)
        {
            TEST_ASSERT_EQUAL_INT(fs, bcast_file_tx_next(tx, frame, (size_t)fs));
            done = bcast_file_rx_frame(rx, frame, (size_t)fs) == BCAST_RX_COMPLETE;
        }
        TEST_ASSERT_TRUE_MESSAGE(done, "receiver never completed the file");
        snprintf(round ? path2 : path1, 600, "%s", bcast_file_rx_last_path(rx));
        if (round) snprintf(name2, sizeof(name2), "%s", bcast_file_rx_last_name(rx));
        free(frame);
        bcast_file_tx_close(tx);
    }
    TEST_ASSERT_TRUE(strcmp(path1, path2) != 0);
    TEST_ASSERT_EQUAL_STRING("same.txt.1", name2);
    assert_bytes_in_file(path1, d1, N);
    assert_bytes_in_file(path2, d2, N);
    remove(path1); remove(path2); rmdir(dir);
    bcast_file_rx_close(rx);
    free(d1); free(d2);
}

/* Periodic loss must not be able to starve the transfer.
 *
 * RaptorQ codes each source block independently, so a symbol for one block does
 * nothing for another.  With the default Z=16 partitioning, a loss pattern
 * whose period matches the carousel hits the same block every cycle and that
 * block receives NOTHING -- measured: 0 symbols out of 15000 dropped, never
 * decoding after 60000 frames.  Encoding as a single block removes the failure
 * mode outright, because then there is only one block to feed and any K+e
 * symbols decode it.
 *
 * This pins that.  It fails if the encoder ever goes back to multi-block for a
 * file this size. */
void test_periodic_loss_does_not_starve_a_block(void)
{
    char err[160] = {0};
    write_file(TMP, 20000, 31);
    bcast_file_tx_t *tx = bcast_file_tx_open(TMP, 0, 0, 0, err, sizeof(err));
    TEST_ASSERT_NOT_NULL_MESSAGE(tx, err);

    size_t bundle_bytes; int blocks;
    bcast_file_tx_source(tx, &bundle_bytes, &blocks);
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, blocks,
        "a file this size must encode as ONE source block");

    int fs = bcast_file_tx_frame_size(tx);
    uint8_t *frame = malloc((size_t)fs);
    nanorq *dec = NULL; struct ioctx *rio = NULL;
    const char *outf = TMP_OUT;
    int sent = 0, done = 0;

    /* Drop on a strict period -- the pattern that starved a block before. */
    for (int i = 0; i < 20000 && !done; i++)
    {
        TEST_ASSERT_EQUAL_INT(fs, bcast_file_tx_next(tx, frame, (size_t)fs));
        sent++;
        if (sent % 4 == 0) continue;

        if (!dec)
        {
            dec = nanorq_decoder_new(rx_oti_common(frame), rx_oti_scheme(frame));
            TEST_ASSERT_NOT_NULL(dec);
            rio = ioctx_from_file(outf, 0);
        }
        const uint8_t *tagp = frame + 1 + BCAST_CONFIG_BODY_SIZE;
        uint32_t tag = ((uint32_t)tagp[0] << 24) | tagp[1] | ((uint32_t)tagp[2] << 8);
        nanorq_decoder_add_symbol(dec, frame + BCAST_FRAME_OVERHEAD, tag, rio);
        done = 1;
        for (int b = 0; b < nanorq_blocks(dec); b++)
            if (!nanorq_repair_block(dec, rio, b)) { done = 0; break; }
    }
    TEST_ASSERT_TRUE_MESSAGE(done, "periodic loss starved the transfer");

    rio->destroy(rio);
    nanorq_free(dec);
    bcast_file_tx_close(tx);
    free(frame);
    remove(TMP); remove(outf);
}

/* ---- TX straight into RX ---- */

/* The pair must work together, joining mid-carousel and surviving loss, and the
 * receiver must write the file under the name the sender gave it. */
void test_tx_and_rx_complete_a_transfer(void)
{
    char err[192] = {0};
    const size_t N = 5000;
    write_file(TMP, N, 41);

    char dir[] = "/tmp/.mercury_bcast_rxdirXXXXXX";
    TEST_ASSERT_NOT_NULL(mkdtemp(dir));

    bcast_file_tx_t *tx = bcast_file_tx_open(TMP, 0, 0, 0, err, sizeof(err));
    TEST_ASSERT_NOT_NULL_MESSAGE(tx, err);
    bcast_file_rx_t *rx = bcast_file_rx_open(0, dir, err, sizeof(err));
    TEST_ASSERT_NOT_NULL_MESSAGE(rx, err);

    int fs = bcast_file_tx_frame_size(tx);
    uint8_t *frame = malloc((size_t)fs);
    srand(4242);

    /* Skip the first few frames outright: a receiver tunes in mid-carousel. */
    for (int i = 0; i < 3; i++)
        TEST_ASSERT_EQUAL_INT(fs, bcast_file_tx_next(tx, frame, (size_t)fs));

    int done = 0;
    for (int i = 0; i < 5000 && !done; i++)
    {
        TEST_ASSERT_EQUAL_INT(fs, bcast_file_tx_next(tx, frame, (size_t)fs));
        if (rand() % 100 < 20) continue;                 /* 20% loss */
        switch (bcast_file_rx_frame(rx, frame, (size_t)fs))
        {
        case BCAST_RX_COMPLETE: done = 1; break;
        case BCAST_RX_ERROR:    TEST_FAIL_MESSAGE(bcast_file_rx_error(rx)); break;
        default: break;
        }
    }
    TEST_ASSERT_TRUE_MESSAGE(done, "receiver never completed the file");
    TEST_ASSERT_EQUAL_STRING(".mercury_bcast_test.bin", bcast_file_rx_last_name(rx));

    /* contents must match the original exactly */
    uint8_t *a = malloc(N), *b = malloc(N);
    FILE *f = fopen(TMP, "rb"); TEST_ASSERT_EQUAL_size_t(N, fread(a, 1, N, f)); fclose(f);
    f = fopen(bcast_file_rx_last_path(rx), "rb");
    TEST_ASSERT_NOT_NULL(f);
    TEST_ASSERT_EQUAL_size_t(N, fread(b, 1, N, f));
    fclose(f);
    TEST_ASSERT_EQUAL_MEMORY(a, b, N);

    /* The sender keeps going; that must not restart the same file. */
    for (int i = 0; i < 20; i++)
    {
        TEST_ASSERT_EQUAL_INT(fs, bcast_file_tx_next(tx, frame, (size_t)fs));
        TEST_ASSERT_EQUAL_INT(BCAST_RX_IGNORED, bcast_file_rx_frame(rx, frame, (size_t)fs));
    }

    free(a); free(b); free(frame);
    bcast_file_tx_close(tx);
    bcast_file_rx_close(rx);
    remove(TMP);
}

/* From memory (the host's carousel): the bytes and the name it is filed
 * under arrive as a file would; a name with a path is refused at the sender,
 * as the receiver would refuse it. */
void test_tx_from_memory_completes_a_transfer(void)
{
    char err[192] = {0};
    const size_t N = 3000;
    uint8_t *data = malloc(N);
    for (size_t i = 0; i < N; i++) data[i] = (uint8_t)(i * 7 + 3);

    TEST_ASSERT_NULL(bcast_file_tx_open_mem("../etc/passwd", data, N, 0, 1, 0, err, sizeof(err)));
    TEST_ASSERT_NULL(bcast_file_tx_open_mem("..", data, N, 0, 1, 0, err, sizeof(err)));
    TEST_ASSERT_NULL(bcast_file_tx_open_mem("msg.txt", data, 0, 0, 1, 0, err, sizeof(err)));

    char dir[] = "/tmp/.mercury_bcast_rxdirXXXXXX";
    TEST_ASSERT_NOT_NULL(mkdtemp(dir));
    bcast_file_tx_t *tx = bcast_file_tx_open_mem("msg.txt", data, N, 0, 0, 0, err, sizeof(err));
    TEST_ASSERT_NOT_NULL_MESSAGE(tx, err);
    data[0] ^= 0xFF;                                   /* the sender copied it */
    bcast_file_rx_t *rx = bcast_file_rx_open(0, dir, err, sizeof(err));
    TEST_ASSERT_NOT_NULL_MESSAGE(rx, err);

    int fs = bcast_file_tx_frame_size(tx);
    uint8_t *frame = malloc((size_t)fs);
    int done = 0;
    for (int i = 0; i < 5000 && !done; i++)
    {
        TEST_ASSERT_EQUAL_INT(fs, bcast_file_tx_next(tx, frame, (size_t)fs));
        done = bcast_file_rx_frame(rx, frame, (size_t)fs) == BCAST_RX_COMPLETE;
    }
    TEST_ASSERT_TRUE_MESSAGE(done, "receiver never completed the file");
    TEST_ASSERT_EQUAL_STRING("msg.txt", bcast_file_rx_last_name(rx));

    uint8_t *b = malloc(N);
    FILE *f = fopen(bcast_file_rx_last_path(rx), "rb");
    TEST_ASSERT_NOT_NULL(f);
    TEST_ASSERT_EQUAL_size_t(N, fread(b, 1, N, f));
    fclose(f);
    data[0] ^= 0xFF;
    TEST_ASSERT_EQUAL_MEMORY(data, b, N);
    remove(bcast_file_rx_last_path(rx));
    rmdir(dir);

    free(b); free(frame); free(data);
    bcast_file_tx_close(tx);
    bcast_file_rx_close(rx);
}

/* A broadcast chat line exactly one frame long must NOT be mistaken for a file
 * frame.
 *
 * The header's top three bits are 3 for any byte in 0x60..0x7F -- backtick and
 * every lowercase letter -- so "hello everyone, ..." padded to the frame size
 * carries what looks like our packet type AND a non-zero session id.  Claiming
 * it would swallow the message and reset a decode in progress.  The OTI check
 * is what keeps them apart. */
void test_rx_ignores_a_chat_line_that_fills_a_frame(void)
{
    char err[192] = {0};
    char dir[] = "/tmp/.mercury_bcast_chatXXXXXX";
    TEST_ASSERT_NOT_NULL(mkdtemp(dir));
    bcast_file_rx_t *rx = bcast_file_rx_open(0, dir, err, sizeof(err));
    TEST_ASSERT_NOT_NULL_MESSAGE(rx, err);

    const int fs = bcast_file_mode_frame_size(0);
    uint8_t *frame = malloc((size_t)fs);

    /* Every lowercase first letter, at exactly frame_size. */
    for (char c = 'a'; c <= 'z'; c++)
    {
        memset(frame, ' ', (size_t)fs);
        frame[0] = (uint8_t)c;
        snprintf((char *)frame + 1, (size_t)fs - 1,
                 "%c this is a broadcast chat line that fills the frame", c);
        TEST_ASSERT_EQUAL_UINT8(BCAST_PACKET_RQ_CONFIG,
            (uint8_t)((frame[0] >> BCAST_PACKET_TYPE_SHIFT) & BCAST_PACKET_TYPE_MASK));
        TEST_ASSERT_EQUAL_INT_MESSAGE(BCAST_RX_IGNORED,
            bcast_file_rx_frame(rx, frame, (size_t)fs),
            "a chat line was claimed as a file frame");
    }

    /* And a real frame is still accepted afterwards, so the gate is not just
     * refusing everything. */
    write_file(TMP, 4000, 71);
    bcast_file_tx_t *tx = bcast_file_tx_open(TMP, 0, 0, 0, err, sizeof(err));
    TEST_ASSERT_NOT_NULL_MESSAGE(tx, err);
    TEST_ASSERT_EQUAL_INT(fs, bcast_file_tx_next(tx, frame, (size_t)fs));
    TEST_ASSERT_NOT_EQUAL_INT_MESSAGE(BCAST_RX_IGNORED,
        bcast_file_rx_frame(rx, frame, (size_t)fs),
        "the gate rejected a genuine frame");

    bcast_file_tx_close(tx);
    bcast_file_rx_close(rx);
    free(frame);
    remove(TMP);
}

/* Traffic from other users of the broadcast plane -- chat, a different mode --
 * must be passed over, not mistaken for corruption. */
void test_rx_ignores_frames_that_are_not_ours(void)
{
    char err[192] = {0};
    char dir[] = "/tmp/.mercury_bcast_rxdir2XXXXXX";
    TEST_ASSERT_NOT_NULL(mkdtemp(dir));
    bcast_file_rx_t *rx = bcast_file_rx_open(0, dir, err, sizeof(err));
    TEST_ASSERT_NOT_NULL_MESSAGE(rx, err);

    uint8_t buf[510];
    memset(buf, 0, sizeof(buf));

    /* wrong length (a chat frame) */
    TEST_ASSERT_EQUAL_INT(BCAST_RX_IGNORED, bcast_file_rx_frame(rx, buf, 40));
    /* right length, wrong packet type */
    buf[0] = (uint8_t)(0x01 << BCAST_PACKET_TYPE_SHIFT) | 3;
    TEST_ASSERT_EQUAL_INT(BCAST_RX_IGNORED, bcast_file_rx_frame(rx, buf, sizeof(buf)));
    /* right type, session 0 is "no session" */
    buf[0] = (uint8_t)(BCAST_PACKET_RQ_CONFIG << BCAST_PACKET_TYPE_SHIFT);
    TEST_ASSERT_EQUAL_INT(BCAST_RX_IGNORED, bcast_file_rx_frame(rx, buf, sizeof(buf)));

    bcast_file_rx_close(rx);
}

/* A payload that is not one of our bundles must still be saved.
 *
 * hermes-broadcast's broadcast_daemon transmits the bare file -- the bundle is
 * OUR convention for carrying a filename, not part of RaptorQ.  The decode
 * having succeeded means the data is good; discarding it for lacking our
 * wrapper would throw away a file we already have.  It is written under a
 * timestamped name instead, which is what the daemon itself does. */
void test_rx_saves_a_payload_that_is_not_a_bundle(void)
{
    char err[192] = {0};
    char dir[] = "/tmp/.mercury_bcast_rawXXXXXX";
    TEST_ASSERT_NOT_NULL(mkdtemp(dir));

    /* Encode a RAW payload (no bundle header) exactly as a foreign sender
     * would: same frame layout, different contents. */
    const size_t N = 1200;
    uint8_t *raw = malloc(N);
    for (size_t i = 0; i < N; i++) raw[i] = (uint8_t)(i * 7 + 3);
    FILE *f = fopen(TMP, "wb");
    TEST_ASSERT_NOT_NULL(f);
    TEST_ASSERT_EQUAL_size_t(N, fwrite(raw, 1, N, f));
    fclose(f);

    /* bcast_file_tx_open bundles, so drive nanorq directly for the raw case. */
    struct ioctx *io = ioctx_from_mem_ro(raw, N);
    TEST_ASSERT_NOT_NULL(io);
    const int mode = 0;
    int fs = bcast_file_mode_frame_size(mode);
    /* The symbol size is FIXED and mode-independent now, and a frame carries
     * several of them behind one tag -- so a foreign sender has to be imitated
     * at that layout, not at one-symbol-per-frame. */
    size_t sym = BCAST_SYMBOL_SIZE_MIN;
    const unsigned per = bcast_syms_per_frame((size_t)fs, sym);
    TEST_ASSERT_GREATER_THAN_UINT32(1, per);
    nanorq *enc = nanorq_encoder_new(N, (uint16_t)sym, 1);
    TEST_ASSERT_NOT_NULL(enc);
    nanorq_set_max_esi(enc, BCAST_MAX_ESI);
    int blocks = nanorq_blocks(enc);
    sym = nanorq_symbol_size(enc);
    for (int b = 0; b < blocks; b++) nanorq_generate_symbols(enc, b, io);

    uint8_t cfg[BCAST_CONFIG_BODY_SIZE] = {0};
    nanorq_oti_common_reduced(enc, cfg);
    nanorq_oti_scheme_specific_align1(enc, cfg + 5);

    bcast_file_rx_t *rx = bcast_file_rx_open(mode, dir, err, sizeof(err));
    TEST_ASSERT_NOT_NULL_MESSAGE(rx, err);

    uint8_t *frame = malloc((size_t)fs);
    int done = 0;
    for (uint32_t esi = 0; esi < 500 && !done; esi += per)
    {
        for (int b = 0; b < blocks && !done; b++)
        {
            memset(frame, 0, (size_t)fs);
            /* `per` consecutive ESIs of one block, described by one tag. */
            for (unsigned k = 0; k < per; k++)
                TEST_ASSERT_EQUAL_UINT64(sym,
                    nanorq_encode(enc, frame + BCAST_FRAME_OVERHEAD + k * sym,
                                  esi + k, (uint8_t)b, io));
            memcpy(frame + 1, cfg, BCAST_CONFIG_BODY_SIZE);
            nanorq_tag_reduced((uint8_t)b, esi, frame + 1 + BCAST_CONFIG_BODY_SIZE);
            bcast_write_frame_header(frame, BCAST_PACKET_RQ_CONFIG, 7);
            if (bcast_file_rx_frame(rx, frame, (size_t)fs) == BCAST_RX_COMPLETE)
                done = 1;
        }
    }
    TEST_ASSERT_TRUE_MESSAGE(done, "an un-bundled payload was not accepted");

    /* named by time, not by a name we never received */
    TEST_ASSERT_EQUAL_INT(0, strncmp(bcast_file_rx_last_name(rx), "broadcast_", 10));

    uint8_t *back = malloc(N);
    f = fopen(bcast_file_rx_last_path(rx), "rb");
    TEST_ASSERT_NOT_NULL(f);
    TEST_ASSERT_EQUAL_size_t(N, fread(back, 1, N, f));
    fclose(f);
    TEST_ASSERT_EQUAL_MEMORY(raw, back, N);

    free(raw); free(back); free(frame);
    nanorq_free(enc); io->destroy(io);
    bcast_file_rx_close(rx);
    remove(TMP);
}

/* ---- broadcast key ([crypto] broadcast_key_file) ----
 * The key is process-wide and a sender seals when it OPENS the file, so one
 * process plays both stations by changing the key between open and receive. */

static const uint8_t KEY_A[BCAST_AEAD_KEYLEN] = { 0xA1, 0xA2, 0xA3, 0xA4 };
static const uint8_t KEY_B[BCAST_AEAD_KEYLEN] = { 0xB1, 0xB2, 0xB3, 0xB4 };

/* Carry a whole carousel to rx, lossless; returns the receiver's last result. */
static bcast_rx_result_t carry(bcast_file_tx_t *tx, bcast_file_rx_t *rx)
{
    int fs = bcast_file_tx_frame_size(tx);
    uint8_t *frame = malloc((size_t)fs);
    bcast_rx_result_t r = BCAST_RX_IGNORED;

    for (int i = 0; i < 5000; i++)
    {
        TEST_ASSERT_EQUAL_INT(fs, bcast_file_tx_next(tx, frame, (size_t)fs));
        r = bcast_file_rx_frame(rx, frame, (size_t)fs);
        if (r == BCAST_RX_COMPLETE || r == BCAST_RX_ERROR)
            break;
    }
    free(frame);
    return r;
}

static void assert_file_equals(const char *path, const char *orig, size_t n)
{
    uint8_t *a = malloc(n), *b = malloc(n + 1);
    FILE *f = fopen(orig, "rb");
    TEST_ASSERT_EQUAL_size_t(n, fread(a, 1, n, f)); fclose(f);
    f = fopen(path, "rb");
    TEST_ASSERT_NOT_NULL(f);
    TEST_ASSERT_EQUAL_size_t(n, fread(b, 1, n + 1, f)); fclose(f);
    TEST_ASSERT_EQUAL_MEMORY(a, b, n);
    free(a); free(b);
}

/* Sealed with the station key, received with it: same name, same bytes, and
 * the receiver knows it arrived encrypted. */
void test_keyed_transfer_round_trips(void)
{
    char err[192] = {0};
    char dir[] = "/tmp/.mercury_bcast_rxdirXXXXXX";
    const size_t N = 5000;

    if (!bcast_aead_available()) TEST_IGNORE_MESSAGE("built without libsodium");
    TEST_ASSERT_NOT_NULL(mkdtemp(dir));
    write_file(TMP, N, 77);

    bcast_file_set_key(KEY_A, true);
    bcast_file_tx_t *tx = bcast_file_tx_open(TMP, 0, 0, 0, err, sizeof(err));
    TEST_ASSERT_NOT_NULL_MESSAGE(tx, err);
    bcast_file_rx_t *rx = bcast_file_rx_open(0, dir, err, sizeof(err));
    TEST_ASSERT_NOT_NULL_MESSAGE(rx, err);

    TEST_ASSERT_EQUAL_INT_MESSAGE(BCAST_RX_COMPLETE, carry(tx, rx), bcast_file_rx_error(rx));
    TEST_ASSERT_TRUE(bcast_file_rx_last_encrypted(rx));
    TEST_ASSERT_EQUAL_STRING(".mercury_bcast_test.bin", bcast_file_rx_last_name(rx));
    assert_file_equals(bcast_file_rx_last_path(rx), TMP, N);

    bcast_file_tx_close(tx);
    bcast_file_rx_close(rx);
    bcast_file_set_key(NULL, false);
    remove(TMP);
}

/* The largest legal file, sealed, is 41 bytes over BCAST_FILE_MAX_BYTES; a
 * receiver must still accept the size it announces on the first frame. */
void test_sealed_file_at_the_size_limit_is_accepted(void)
{
    char err[192] = {0};
    char dir[] = "/tmp/.mercury_bcast_rxdirXXXXXX";
    const size_t N = BCAST_FILE_MAX_BYTES - 4 - 1 - strlen(".mercury_bcast_test.bin");
    size_t expect = 0;

    if (!bcast_aead_available()) TEST_IGNORE_MESSAGE("built without libsodium");
    TEST_ASSERT_NOT_NULL(mkdtemp(dir));
    write_file(TMP, N, 80);

    bcast_file_set_key(KEY_A, true);
    bcast_file_tx_t *tx = bcast_file_tx_open(TMP, 0, 0, 0, err, sizeof(err));
    TEST_ASSERT_NOT_NULL_MESSAGE(tx, err);
    bcast_file_rx_t *rx = bcast_file_rx_open(0, dir, err, sizeof(err));
    TEST_ASSERT_NOT_NULL_MESSAGE(rx, err);

    int fs = bcast_file_tx_frame_size(tx);
    uint8_t *frame = malloc((size_t)fs);
    for (int i = 0; i < 10; i++)
    {
        TEST_ASSERT_EQUAL_INT(fs, bcast_file_tx_next(tx, frame, (size_t)fs));
        TEST_ASSERT_NOT_EQUAL_MESSAGE(BCAST_RX_ERROR,
                                      bcast_file_rx_frame(rx, frame, (size_t)fs),
                                      bcast_file_rx_error(rx));
    }
    bcast_file_rx_stats(rx, NULL, &expect);
    TEST_ASSERT_EQUAL_size_t(BCAST_FILE_MAX_BYTES + BCAST_AEAD_OVERHEAD, expect);

    free(frame);
    bcast_file_tx_close(tx);
    bcast_file_rx_close(rx);
    bcast_file_set_key(NULL, false);
    remove(TMP);
}

/* A keyed station still receives a clear sender, as a clear file: clear and
 * encrypted objects share one carousel. */
void test_keyed_receiver_still_takes_a_clear_file(void)
{
    char err[192] = {0};
    char dir[] = "/tmp/.mercury_bcast_rxdirXXXXXX";
    const size_t N = 3000;

    if (!bcast_aead_available()) TEST_IGNORE_MESSAGE("built without libsodium");
    TEST_ASSERT_NOT_NULL(mkdtemp(dir));
    write_file(TMP, N, 78);

    bcast_file_set_key(NULL, false);
    bcast_file_tx_t *tx = bcast_file_tx_open(TMP, 0, 0, 0, err, sizeof(err));
    TEST_ASSERT_NOT_NULL_MESSAGE(tx, err);
    bcast_file_set_key(KEY_A, false);
    bcast_file_rx_t *rx = bcast_file_rx_open(0, dir, err, sizeof(err));
    TEST_ASSERT_NOT_NULL_MESSAGE(rx, err);

    TEST_ASSERT_EQUAL_INT_MESSAGE(BCAST_RX_COMPLETE, carry(tx, rx), bcast_file_rx_error(rx));
    TEST_ASSERT_FALSE(bcast_file_rx_last_encrypted(rx));
    TEST_ASSERT_EQUAL_STRING(".mercury_bcast_test.bin", bcast_file_rx_last_name(rx));
    assert_file_equals(bcast_file_rx_last_path(rx), TMP, N);

    bcast_file_tx_close(tx);
    bcast_file_rx_close(rx);
    bcast_file_set_key(NULL, false);
    remove(TMP);
}

/* Another network's object never comes out as that network's file: the name
 * and contents stay sealed, and it is not reported as encrypted-for-us. */
void test_another_keys_file_does_not_open(void)
{
    char err[192] = {0};
    char dir[] = "/tmp/.mercury_bcast_rxdirXXXXXX";
    const size_t N = 3000;

    if (!bcast_aead_available()) TEST_IGNORE_MESSAGE("built without libsodium");
    TEST_ASSERT_NOT_NULL(mkdtemp(dir));
    write_file(TMP, N, 79);

    bcast_file_set_key(KEY_A, false);
    bcast_file_tx_t *tx = bcast_file_tx_open(TMP, 0, 0, 0, err, sizeof(err));
    TEST_ASSERT_NOT_NULL_MESSAGE(tx, err);
    bcast_file_set_key(KEY_B, false);
    bcast_file_rx_t *rx = bcast_file_rx_open(0, dir, err, sizeof(err));
    TEST_ASSERT_NOT_NULL_MESSAGE(rx, err);

    carry(tx, rx);
    TEST_ASSERT_FALSE(bcast_file_rx_last_encrypted(rx));
    /* Saved raw, like any file that is not one of our bundles. */
    TEST_ASSERT_EQUAL_INT(0, strncmp(bcast_file_rx_last_name(rx), "broadcast_", 10));

    bcast_file_tx_close(tx);
    bcast_file_rx_close(rx);
    bcast_file_set_key(NULL, false);
    remove(TMP);
}

/* [crypto] mode = required with no broadcast key: nothing is sent at all,
 * rather than a file in the clear (#410 review). */
void test_required_without_a_key_sends_nothing(void)
{
    char err[192] = {0};

    if (!bcast_aead_available()) TEST_IGNORE_MESSAGE("built without libsodium");
    write_file(TMP, 2000, 81);
    bcast_file_set_key(NULL, true);
    TEST_ASSERT_NULL(bcast_file_tx_open(TMP, 0, 0, 0, err, sizeof(err)));
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(err, "required"), err);
    TEST_ASSERT_NULL(bcast_file_tx_open_mem("x.bin", (const uint8_t *)"hello", 5, 0, 0, 0, err, sizeof(err)));
    bcast_file_set_key(NULL, false);
    remove(TMP);
}

/* ...and a required receiver drops what is not sealed with its key, a clear
 * file or another key's alike, with the reason in its error: ARQ's required
 * mode never delivers a clear byte either. */
static void required_drops(const uint8_t *tx_key)
{
    char err[192] = {0};
    char dir[] = "/tmp/.mercury_bcast_rxdirXXXXXX";

    if (!bcast_aead_available()) TEST_IGNORE_MESSAGE("built without libsodium");
    TEST_ASSERT_NOT_NULL(mkdtemp(dir));
    write_file(TMP, 3000, 82);

    bcast_file_set_key(tx_key, false);
    bcast_file_tx_t *tx = bcast_file_tx_open(TMP, 0, 0, 0, err, sizeof(err));
    TEST_ASSERT_NOT_NULL_MESSAGE(tx, err);
    bcast_file_set_key(KEY_A, true);
    bcast_file_rx_t *rx = bcast_file_rx_open(0, dir, err, sizeof(err));
    TEST_ASSERT_NOT_NULL_MESSAGE(rx, err);

    TEST_ASSERT_EQUAL_INT(BCAST_RX_ERROR, carry(tx, rx));
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(bcast_file_rx_error(rx), "dropped"), bcast_file_rx_error(rx));
    TEST_ASSERT_FALSE(bcast_file_rx_last_encrypted(rx));

    bcast_file_tx_close(tx);
    bcast_file_rx_close(rx);
    bcast_file_set_key(NULL, false);
    remove(TMP);
}
void test_required_receiver_drops_a_clear_file(void)       { required_drops(NULL); }
void test_required_receiver_drops_another_keys_file(void)  { required_drops(KEY_B); }

int main(void)
{
    if (!mkdtemp(tmp_dir)) {
        perror("mkdtemp");
        return 1;
    }
    snprintf(TMP, sizeof(TMP), "%s/.mercury_bcast_test.bin", tmp_dir);
    snprintf(TMP_OUT, sizeof(TMP_OUT), "%s/.mercury_bcast_out.bin", tmp_dir);
    UNITY_BEGIN();
    RUN_TEST(test_rx_saves_a_payload_that_is_not_a_bundle);
    RUN_TEST(test_required_without_a_key_sends_nothing);
    RUN_TEST(test_required_receiver_drops_a_clear_file);
    RUN_TEST(test_required_receiver_drops_another_keys_file);
    RUN_TEST(test_tx_and_rx_complete_a_transfer);
    RUN_TEST(test_tx_from_memory_completes_a_transfer);
    RUN_TEST(test_rx_ignores_frames_that_are_not_ours);
    RUN_TEST(test_rx_ignores_a_chat_line_that_fills_a_frame);
    RUN_TEST(test_periodic_loss_does_not_starve_a_block);
    RUN_TEST(test_bundle_round_trips_name_and_contents);
    RUN_TEST(test_bundle_sends_only_the_basename);
    RUN_TEST(test_bundle_parse_rejects_malformed_and_hostile_input);
    RUN_TEST(test_bundle_parse_rejects_names_a_windows_receiver_would_misread);
    RUN_TEST(test_a_file_received_twice_under_one_name_keeps_both);
    RUN_TEST(test_clean_channel_recovers_the_file);
    RUN_TEST(test_lossy_channel_recovers_the_file);
    RUN_TEST(test_small_robust_mode_recovers_the_file);
    RUN_TEST(test_fast_mode_recovers_the_file);
    RUN_TEST(test_every_frame_is_self_describing);
    RUN_TEST(test_cycle_budget_is_honoured);
    RUN_TEST(test_oversized_file_is_refused);
    RUN_TEST(test_keyed_transfer_round_trips);
    RUN_TEST(test_sealed_file_at_the_size_limit_is_accepted);
    RUN_TEST(test_keyed_receiver_still_takes_a_clear_file);
    RUN_TEST(test_another_keys_file_does_not_open);
    RUN_TEST(test_empty_and_missing_files_are_refused);
    RUN_TEST(test_modes_too_small_for_broadcast_are_refused);
    RUN_TEST(test_symbol_size_is_fixed_across_modes);
    RUN_TEST(test_symbol_is_mode_independent_but_rx_takes_one_mode);
    int failures = UNITY_END();
    remove(TMP); remove(TMP_OUT);          /* a failed test leaves them */
    rmdir(tmp_dir);
    return failures;
}
