/* Deterministic unit tests for the channel-busy (occupancy) classifier.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Drives channel_busy_update() with synthetic 512-bin spectra on a virtual
 * clock (no audio, no threads).  Verifies: stays CLEAR on noise; asserts BUSY
 * only after the on-debounce; releases only after the hang time; and does not
 * flap on a borderline signal.
 */
#include "unity.h"
#include "channel_busy.h"

#include <string.h>
#include <math.h>

#define NBINS 512
#define FS    8000            /* bin i centred at i*(FS/2)/NBINS = i*7.8125 Hz  */

static busy_cfg_t   cfg;
static busy_state_t st;
static float        spec[NBINS];

void setUp(void)
{
    cfg = BUSY_CFG_DEFAULT;   /* threshold 10 dB, hyst 3, on 300 ms, hang 1500  */
    channel_busy_init(&st);
}
void tearDown(void) {}

/* Fill the whole spectrum with a flat noise level (dB). */
static void fill_noise(float noise_db)
{
    for (int i = 0; i < NBINS; i++) spec[i] = noise_db;
}

/* Add an in-passband signal (a peak `signal_db` at ~1500 Hz => bin 192). */
static void add_passband_signal(float signal_db)
{
    spec[192] = signal_db;
    spec[191] = signal_db - 2.0f;
    spec[193] = signal_db - 2.0f;
}

/* Feed one spectrum frame; returns true if the debounced state changed. */
static bool feed(uint64_t now_ms, bool *busy_out)
{
    return channel_busy_update(&st, &cfg, spec, NBINS, FS, now_ms, busy_out);
}

/* --- Tests --------------------------------------------------------------- */

/* Flat noise only: never goes BUSY. */
void test_noise_stays_clear(void)
{
    bool busy = true;
    for (uint64_t t = 0; t <= 5000; t += 50) {
        fill_noise(-100.0f);
        bool changed = feed(t, &busy);
        TEST_ASSERT_FALSE(changed);
        TEST_ASSERT_FALSE(busy);
    }
}

/* A strong in-band signal asserts BUSY, but only after on_debounce_ms. */
void test_signal_asserts_busy_after_debounce(void)
{
    bool busy = false;

    /* Seed the noise floor first (a few quiet frames). */
    for (uint64_t t = 0; t < 500; t += 50) { fill_noise(-100.0f); feed(t, &busy); }
    TEST_ASSERT_FALSE(busy);

    /* Signal 25 dB over floor appears at t=500; on_debounce is 300 ms. */
    bool became_busy = false;
    uint64_t busy_at = 0;
    for (uint64_t t = 500; t <= 1200; t += 50) {
        fill_noise(-100.0f);
        add_passband_signal(-75.0f);   /* 25 dB above the -100 floor */
        if (feed(t, &busy) && busy) { became_busy = true; busy_at = t; break; }
    }
    TEST_ASSERT_TRUE(became_busy);
    /* First crossing at t=500 starts debounce; BUSY asserts >= 300 ms later. */
    TEST_ASSERT_GREATER_OR_EQUAL_UINT64(800, busy_at);
}

/* Once BUSY, a brief signal drop does NOT immediately clear (hang time). */
void test_busy_holds_through_hang(void)
{
    bool busy = false;
    /* Drive to BUSY. */
    for (uint64_t t = 0; t <= 1500; t += 50) {
        fill_noise(-100.0f);
        if (t >= 400) add_passband_signal(-70.0f);
        feed(t, &busy);
    }
    TEST_ASSERT_TRUE(busy);

    /* Signal gone from t=1500; hang is 1500 ms => must stay BUSY until ~3000. */
    bool cleared_early = false;
    for (uint64_t t = 1550; t < 2900; t += 50) {
        fill_noise(-100.0f);
        bool changed = feed(t, &busy);
        if (changed && !busy) { cleared_early = true; break; }
    }
    TEST_ASSERT_FALSE(cleared_early);
    TEST_ASSERT_TRUE(busy);

    /* After the full hang elapses it finally clears. */
    bool cleared = false;
    for (uint64_t t = 2900; t < 3600; t += 50) {
        fill_noise(-100.0f);
        if (feed(t, &busy) && !busy) { cleared = true; break; }
    }
    TEST_ASSERT_TRUE(cleared);
    TEST_ASSERT_FALSE(busy);
}

/* A signal that hovers right at the threshold must not rapidly flap. */
void test_borderline_does_not_flap(void)
{
    bool busy = false;
    int transitions = 0;

    for (uint64_t t = 0; t <= 8000; t += 50) {
        fill_noise(-100.0f);
        /* Oscillate the peak around ~threshold (floor -100 + ~10 dB). */
        float peak = (((t / 50) % 2) == 0) ? -90.5f : -89.5f;
        add_passband_signal(peak);
        if (feed(t, &busy)) transitions++;
    }
    /* Hysteresis + debounce/hang must keep this from chattering every frame. */
    TEST_ASSERT_LESS_THAN_INT(4, transitions);
}

/* Out-of-passband energy (below 300 Hz / above 2700 Hz) is ignored. */
void test_out_of_band_energy_ignored(void)
{
    bool busy = true;
    for (uint64_t t = 0; t <= 3000; t += 50) {
        fill_noise(-100.0f);
        spec[5]   = -50.0f;   /* ~39 Hz  — below passband  */
        spec[400] = -50.0f;   /* ~3125 Hz — above passband */
        feed(t, &busy);
    }
    TEST_ASSERT_FALSE(busy);
}

/* --- Realistic noise ------------------------------------------------------
 * The tests above use a flat "noise" spectrum, every bin at the same level --
 * which is how a classifier comparing the loudest bin with the quietest passed
 * them while reporting BUSY on almost every real empty channel: one FFT bin of
 * noise is an exponential variable, and across the passband the loudest sits
 * tens of dB above the quietest.  Each bin here is drawn independently, which
 * is harsher than a real (Hann-windowed, correlated) FFT. */

#define RNG_SEED 88172645463325252ULL
static unsigned long long rng_state = RNG_SEED;
static double urand(void)
{
    rng_state = rng_state * 6364136223846793005ULL + 1442695040888963407ULL;
    return ((double)((rng_state >> 11) & 0x1FFFFFFFFFFFFFULL) + 0.5) / (double)0x20000000000000ULL;
}

/* Exponentially distributed bin powers around a mean of noise_db, plus an
 * optional wideband signal `sig_db` above the noise across 500-2500 Hz. */
static void fill_real_noise(float noise_db, float sig_db)
{
    for (int i = 0; i < NBINS; i++) {
        double p = -log(urand());                         /* mean 1 */
        double f = i * (FS / 2.0) / NBINS;
        if (sig_db > -900.0f && f >= 500.0 && f <= 2500.0)
            p += pow(10.0, sig_db / 10.0);
        spec[i] = noise_db + (float)(10.0 * log10(p));
    }
}

void test_real_noise_stays_clear(void)
{
    for (int seed = 1; seed <= 20; seed++) {
        channel_busy_init(&st);
        rng_state = RNG_SEED * (unsigned long long)seed;
        bool busy = false;
        for (uint64_t t = 0; t <= 120000; t += 50) {
            fill_real_noise(-100.0f, -999.0f);
            feed(t, &busy);
            TEST_ASSERT_FALSE_MESSAGE(busy, "an empty channel read as BUSY");
        }
    }
}

/* A wideband signal (a digital mode) well above the noise asserts BUSY while
 * it lasts and releases once it ends. */
void test_real_wideband_signal_asserts_and_releases(void)
{
    rng_state = RNG_SEED;
    bool busy = false, was_busy = false;
    for (uint64_t t = 0; t < 20000; t += 50) { fill_real_noise(-100.0f, -999.0f); feed(t, &busy); }
    TEST_ASSERT_FALSE(busy);
    for (uint64_t t = 20000; t < 30000; t += 50) {
        fill_real_noise(-100.0f, 12.0f);
        feed(t, &busy);
        if (t >= 21000) {
            TEST_ASSERT_TRUE_MESSAGE(busy, "missed a +12 dB wideband signal");
            was_busy = true;
        }
    }
    TEST_ASSERT_TRUE(was_busy);
    bool cleared = false;
    for (uint64_t t = 30000; t < 40000; t += 50) {
        fill_real_noise(-100.0f, -999.0f);
        if (feed(t, &busy) && !busy) cleared = true;
    }
    TEST_ASSERT_TRUE_MESSAGE(cleared, "BUSY never released after the signal ended");
    TEST_ASSERT_FALSE(busy);
}

/* Digital silence -- a radio's capture while it transmits -- is no audio, not
 * a quiet channel.  Measuring it dragged the floor to ~-220 dB, after which
 * ordinary noise read as a 100 dB signal and BUSY latched for 80 minutes on a
 * field station. */
void test_digital_silence_does_not_latch_busy(void)
{
    rng_state = RNG_SEED;
    bool busy = false;
    for (uint64_t t = 0; t < 10000; t += 50) { fill_real_noise(-100.0f, -999.0f); feed(t, &busy); }
    for (uint64_t t = 10000; t < 13000; t += 50) { fill_noise(-232.0f); feed(t, &busy); }
    for (uint64_t t = 13000; t < 60000; t += 50) {
        fill_real_noise(-100.0f, -999.0f);
        feed(t, &busy);
        TEST_ASSERT_FALSE_MESSAGE(busy, "noise after digital silence read as BUSY");
    }
}

/* Scan hops (docs/TNC.md, "Scanning hosts").  Learn a quiet channel's floor,
 * then move to an empty channel 12 dB noisier: the floor carried over reads
 * that noise as a signal. */
static void learn_quiet_channel(void)
{
    bool busy = false;
    for (uint64_t t = 0; t <= 3000; t += 50) {
        fill_noise(-110.0f);
        feed(t, &busy);
    }
    TEST_ASSERT_FALSE(busy);
}

static bool any_busy_on_noise(uint64_t from, uint64_t to, float noise_db)
{
    bool busy = false, ever = false;
    for (uint64_t t = from; t <= to; t += 50) {
        fill_noise(noise_db);
        feed(t, &busy);
        ever |= busy;
    }
    return ever;
}

void test_hop_to_noisier_channel_reads_busy_on_the_old_floor(void)
{
    learn_quiet_channel();
    TEST_ASSERT_TRUE(any_busy_on_noise(3050, 8000, -98.0f));
}

void test_reseed_on_hop_keeps_a_noisier_channel_clear(void)
{
    learn_quiet_channel();
    channel_busy_reseed(&st);
    TEST_ASSERT_FALSE(any_busy_on_noise(3050, 8000, -98.0f));
    TEST_ASSERT_FLOAT_WITHIN(1.0f, -98.0f, st.noise_floor_db);
}

/* The verdict survives the reseed: a channel that is still busy sends the
 * host no CLEAR/BUSY pair. */
void test_reseed_keeps_a_busy_verdict(void)
{
    bool busy = false;
    for (uint64_t t = 0; t <= 1000; t += 50) {
        fill_noise(-100.0f);
        add_passband_signal(-60.0f);
        feed(t, &busy);
    }
    TEST_ASSERT_TRUE(busy);
    channel_busy_reseed(&st);
    for (uint64_t t = 1050; t <= 5000; t += 50) {
        fill_noise(-100.0f);
        add_passband_signal(-60.0f);
        TEST_ASSERT_FALSE(feed(t, &busy));
        TEST_ASSERT_TRUE(busy);
    }
}

/* Off a busy channel onto a quiet one: CLEAR, after the usual hang. */
void test_reseed_to_quiet_channel_releases_after_hang(void)
{
    bool busy = false;
    for (uint64_t t = 0; t <= 1000; t += 50) {
        fill_noise(-100.0f);
        add_passband_signal(-60.0f);
        feed(t, &busy);
    }
    TEST_ASSERT_TRUE(busy);
    channel_busy_reseed(&st);
    uint64_t cleared_at = 0;
    for (uint64_t t = 1050; t <= 5000 && !cleared_at; t += 50) {
        fill_noise(-100.0f);
        if (feed(t, &busy) && !busy)
            cleared_at = t;
    }
    TEST_ASSERT_TRUE(cleared_at != 0);
    TEST_ASSERT_TRUE(cleared_at - 1050 >= cfg.hang_ms);
}

/* A digital mode covers most of the passband, so the floor candidate sits
 * inside it.  At the normal rise rate the floor climbed under a continuous
 * +12 dB signal and read CLEAR 13 s into it -- telling a host it may key over
 * a transmission in progress.  It must still read BUSY well into a long one. */
void test_long_wideband_signal_is_not_absorbed(void)
{
    rng_state = RNG_SEED;
    bool busy = false;
    for (uint64_t t = 0; t < 20000; t += 50) { fill_real_noise(-100.0f, -999.0f); feed(t, &busy); }
    for (uint64_t t = 20000; t < 80000; t += 50) {
        fill_real_noise(-100.0f, 12.0f);
        feed(t, &busy);
        if (t >= 21000 && t <= 50000)
            TEST_ASSERT_TRUE_MESSAGE(busy, "a continuous signal read CLEAR 30 s in");
    }
}

/* The price of holding the floor: a step up in the noise itself looks exactly
 * like a wideband signal and reads BUSY.  It must still release on its own, or
 * one noisier band condition would silence the host for good. */
void test_noise_step_releases_eventually(void)
{
    rng_state = RNG_SEED;
    bool busy = false, was_busy = false;
    for (uint64_t t = 0; t < 20000; t += 50) { fill_real_noise(-100.0f, -999.0f); feed(t, &busy); }
    for (uint64_t t = 20000; t < 320000; t += 50) {
        fill_real_noise(-88.0f, -999.0f);            /* +12 dB, for good */
        feed(t, &busy);
        if (busy) was_busy = true;
    }
    TEST_ASSERT_TRUE(was_busy);
    TEST_ASSERT_FALSE_MESSAGE(busy, "a 12 dB noise step held BUSY for 5 minutes");
}

/* What a transition is logged with (modem.c): a single tone is one band over
 * the threshold, at the tone's frequency. */
void test_tone_reports_one_band_at_its_frequency(void)
{
    bool busy = false;
    for (uint64_t t = 0; t <= 1000; t += 50) {
        fill_noise(-100.0f);
        add_passband_signal(-60.0f);          /* ~1500 Hz */
        feed(t, &busy);
    }
    TEST_ASSERT_TRUE(busy);
    TEST_ASSERT_EQUAL_INT(1, st.bands_over);
    TEST_ASSERT_TRUE(st.bands > 10);
    TEST_ASSERT_FLOAT_WITHIN(150.0f, 1500.0f, st.peak_hz);
    TEST_ASSERT_TRUE(st.peak_db - st.noise_floor_db >= cfg.threshold_db);
}

/* A wideband signal: most bands over the threshold. */
void test_wideband_signal_reports_many_bands(void)
{
    bool busy = false;
    fill_noise(-100.0f);
    feed(0, &busy);                            /* seed the floor on noise */
    for (uint64_t t = 50; t <= 1000; t += 50) {
        fill_noise(-100.0f);
        for (int i = 77; i <= 320; i++)        /* ~600-2500 Hz */
            spec[i] = -80.0f;
        feed(t, &busy);
    }
    TEST_ASSERT_TRUE(busy);
    TEST_ASSERT_TRUE(st.bands_over > st.bands / 2);
}

/* A receive filter narrower than the passband: the quietest band is under
 * the filter skirt, at the edge. */
void test_narrow_filter_reports_the_quiet_edge(void)
{
    bool busy = false;
    for (uint64_t t = 0; t <= 500; t += 50) {
        fill_noise(-100.0f);
        for (int i = 0; i < 77; i++)           /* below ~600 Hz: filtered out */
            spec[i] = -140.0f;
        feed(t, &busy);
    }
    TEST_ASSERT_TRUE(st.quiet_hz >= (float)BUSY_PASSBAND_LO_HZ);
    TEST_ASSERT_TRUE(st.quiet_hz < 600.0f);
    TEST_ASSERT_FLOAT_WITHIN(1.0f, -140.0f, st.quiet_db);
}

/* ---- The release level on noisy spectra (BUSYTHRESHOLD/BUSYHYSTERESIS) ----
 * Noise whose 150 Hz bands each wander around the floor (Gaussian in dB, one
 * value per band, 1.5 dB spread): the loudest band then sits about 4 dB over
 * the tracked floor, as white noise through modem_stats_get_rx_spectrum() did
 * in the PR #781 review.  A release level near that is hardly ever reached
 * for the whole hang, so BUSY, once up, can stay up on noise alone; that is
 * why the commands refuse a pair under CFG_BUSY_RELEASE_DB_MIN (6 dB). */
#define BAND_NOISE_SD_DB 1.5

static void fill_band_noise(void)
{
    const int lo = BUSY_PASSBAND_LO_HZ * NBINS / (FS / 2);   /* bin 38 */
    const int band_bins = 19;                                 /* ~150 Hz */
    fill_noise(-100.0f);
    for (int b0 = lo; b0 < NBINS; b0 += band_bins) {
        double g = sqrt(-2.0 * log(urand())) * cos(6.283185307179586 * urand());
        float v = -100.0f + (float)(BAND_NOISE_SD_DB * g);
        for (int i = b0; i < b0 + band_bins && i < NBINS; i++)
            spec[i] = v;
    }
}

/* Settle on noise for 20 s, a 3 s tone 25 dB up, then noise: how long after
 * the tone until BUSY clears (ms), or -1 if not within `limit_ms`.  Also
 * returns the loudest band's average excess over the floor before the tone. */
static long clear_after_tone(float threshold_db, float hysteresis_db,
                             uint64_t seed, uint64_t limit_ms, float *excess_out)
{
    cfg.threshold_db  = threshold_db;
    cfg.hysteresis_db = hysteresis_db;
    channel_busy_init(&st);
    rng_state = seed;
    bool busy = false;
    double excess = 0.0;
    int n = 0;
    uint64_t t = 50;
    for (; t <= 20000; t += 50) {
        fill_band_noise();
        feed(t, &busy);
        if (t > 5000) { excess += st.peak_db - st.noise_floor_db; n++; }
    }
    if (excess_out) *excess_out = (float)(excess / n);
    for (; t <= 23000; t += 50) {
        fill_band_noise();
        add_passband_signal(-75.0f);
        feed(t, &busy);
    }
    TEST_ASSERT_TRUE_MESSAGE(busy, "the tone reads BUSY");
    const uint64_t end = t;
    for (; t <= end + limit_ms; t += 50) {
        fill_band_noise();
        feed(t, &busy);
        if (!busy) return (long)(t - end);
    }
    return -1;
}

void test_band_noise_peaks_about_4_db_over_the_floor(void)
{
    for (uint64_t seed = 1; seed <= 8; seed++) {
        float excess = 0.0f;
        clear_after_tone(10.0f, 3.0f, seed * 7919, 60000, &excess);
        TEST_ASSERT_FLOAT_WITHIN(1.0f, 4.0f, excess);
    }
}

/* At the floor (9 / 3: 6 dB) and at the defaults (10 / 3: 7 dB), BUSY clears
 * within seconds of the tone on every seed. */
void test_release_at_the_floor_clears_on_noise(void)
{
    for (uint64_t seed = 1; seed <= 8; seed++) {
        long at_floor = clear_after_tone(9.0f, 3.0f, seed * 7919, 60000, NULL);
        TEST_ASSERT_TRUE(at_floor >= 1500);    /* never before the hang */
        TEST_ASSERT_TRUE(at_floor <= 20000);
        long defaults = clear_after_tone(10.0f, 3.0f, seed * 7919, 60000, NULL);
        TEST_ASSERT_TRUE(defaults >= 1500);
        TEST_ASSERT_TRUE(defaults <= 5000);
    }
}

/* Under it (7 / 3: 4 dB, and 3 / 3: 0 dB) the same noise holds BUSY for the
 * two minutes watched, on every seed: the latch the commands now refuse. */
void test_release_under_the_floor_latches_on_noise(void)
{
    for (uint64_t seed = 1; seed <= 8; seed++) {
        TEST_ASSERT_EQUAL_INT32(-1, clear_after_tone(7.0f, 3.0f, seed * 7919, 120000, NULL));
        TEST_ASSERT_EQUAL_INT32(-1, clear_after_tone(3.0f, 3.0f, seed * 7919, 120000, NULL));
    }
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_noise_stays_clear);
    RUN_TEST(test_signal_asserts_busy_after_debounce);
    RUN_TEST(test_busy_holds_through_hang);
    RUN_TEST(test_borderline_does_not_flap);
    RUN_TEST(test_out_of_band_energy_ignored);
    RUN_TEST(test_real_noise_stays_clear);
    RUN_TEST(test_real_wideband_signal_asserts_and_releases);
    RUN_TEST(test_digital_silence_does_not_latch_busy);
    RUN_TEST(test_hop_to_noisier_channel_reads_busy_on_the_old_floor);
    RUN_TEST(test_reseed_on_hop_keeps_a_noisier_channel_clear);
    RUN_TEST(test_reseed_keeps_a_busy_verdict);
    RUN_TEST(test_reseed_to_quiet_channel_releases_after_hang);
    RUN_TEST(test_long_wideband_signal_is_not_absorbed);
    RUN_TEST(test_noise_step_releases_eventually);
    RUN_TEST(test_tone_reports_one_band_at_its_frequency);
    RUN_TEST(test_wideband_signal_reports_many_bands);
    RUN_TEST(test_narrow_filter_reports_the_quiet_edge);
    RUN_TEST(test_band_noise_peaks_about_4_db_over_the_floor);
    RUN_TEST(test_release_at_the_floor_clears_on_noise);
    RUN_TEST(test_release_under_the_floor_latches_on_noise);
    return UNITY_END();
}
