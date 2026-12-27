/* test_acq_fold_switch -- the folded OFDM burst-acquisition search behind its
 * switch (modem_freedv_set_acq_fold / MERCURY_RX_ACQ_FOLD).
 *
 * What must hold:
 *  - off by default, with no folded search or fold scratch allocation;
 *  - the backend setter and environment reach new instances, environment first;
 *  - environment values follow the ini/empty/"1" rules, and postamble-off searches zero fold diagnostics;
 *  - enabling runs the fold, stock transforms stay lazy, and allocation failures fall back;
 *  - template caches invalidate explicitly and otherwise reuse their cached spectra;
 *  - grid and transform-size changes rebuild or decline the fold without changing results;
 *  - disabling the stock FFT search clears the fold until explicitly re-enabled;
 *  - pool logging counts enabled and declined instances and fold-owned heap bytes;
 *  - each OFDM mode reports whether its acquisition grid supports the fold.
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "unity.h"
#include "freedv_api.h"
#include "freedv_api_internal.h"
#include "ofdm_internal.h"
#include "kiss_fft.h"
#include "modem_freedv.h"
#include "modem_backend.h"

void setUp(void) {}
void tearDown(void) {}

static uint64_t rng_s = 20261207ULL;
static double uni(void)
{
    rng_s ^= rng_s >> 12; rng_s ^= rng_s << 25; rng_s ^= rng_s >> 27;
    return (double)((rng_s * 2685821657736338717ULL) >> 11) / 9007199254740992.0;
}
static double gauss(void)
{
    double u = uni(), v = uni();
    if (u < 1e-300) u = 1e-300;
    return sqrt(-2.0 * log(u)) * cos(2.0 * M_PI * v);
}

static const modem_backend_t *BE;

static void feed_noise_frames(struct freedv *f, int nframes)
{
    short buf[16384];
    unsigned char out[2048] = {0};
    for (int i = 0; i < nframes; i++) {
        int nin = freedv_nin(f);
        TEST_ASSERT_TRUE(nin <= (int)(sizeof(buf) / sizeof(buf[0])));
        for (int k = 0; k < nin; k++)
            buf[k] = (short)(300.0 * gauss());
        freedv_rawdatarx(f, out, buf);
    }
}

static void test_default_off_and_never_used(void)
{
    /* This must stay the first test in the process: it checks the untouched
     * initial value of the modem-layer switch. */
    unsetenv("MERCURY_RX_ACQ_FOLD");
    TEST_ASSERT_EQUAL_INT(0, modem_freedv_acq_fold_setting());
    void *c = BE->open(FREEDV_MODE_DATAC16);
    TEST_ASSERT_NOT_NULL(c);
    BE->configure(c, 1, 0);
    struct freedv *f = (struct freedv *)c;
    TEST_ASSERT_EQUAL_INT(0, freedv_get_acq_fold_enable(f));
    feed_noise_frames(f, 40);
    TEST_ASSERT_EQUAL_INT(0, (int)f->ofdm->acq_fold_used);
    TEST_ASSERT_NULL(f->ofdm->acq_fold_buf);
    BE->close(c);
}

static void test_switch_reaches_backend_instances(void)
{
    unsetenv("MERCURY_RX_ACQ_FOLD");
    modem_freedv_set_acq_fold(1);
    int modes[] = { FREEDV_MODE_DATAC16, FREEDV_MODE_DATAC15, FREEDV_MODE_DATAC1,
                    FREEDV_MODE_DATAC3, FREEDV_MODE_DATAC17 };
    for (unsigned i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) {
        void *c = BE->open(modes[i]);
        TEST_ASSERT_NOT_NULL(c);
        TEST_ASSERT_EQUAL_INT(1, freedv_get_acq_fold_enable((struct freedv *)c));
        BE->close(c);
    }
    setenv("MERCURY_RX_ACQ_FOLD", "0", 1); /* the environment wins */
    void *c = BE->open(FREEDV_MODE_DATAC16);
    TEST_ASSERT_NOT_NULL(c);
    TEST_ASSERT_EQUAL_INT(0, freedv_get_acq_fold_enable((struct freedv *)c));
    BE->close(c);

    modem_freedv_set_acq_fold(0);
    setenv("MERCURY_RX_ACQ_FOLD", "1", 1);
    c = BE->open(FREEDV_MODE_DATAC16);
    TEST_ASSERT_NOT_NULL(c);
    TEST_ASSERT_EQUAL_INT(1, freedv_get_acq_fold_enable((struct freedv *)c));
    BE->close(c);

    unsetenv("MERCURY_RX_ACQ_FOLD");
    c = BE->open(FREEDV_MODE_DATAC16);
    TEST_ASSERT_NOT_NULL(c);
    TEST_ASSERT_EQUAL_INT(0, freedv_get_acq_fold_enable((struct freedv *)c));
    BE->close(c);
}

static void test_env_value_rules(void)
{
    static const struct {
        const char *value;
        int expected;
    } on_cases[] = {
        { "", 1 }, { "1", 1 }, { "0", 0 }, { "true", 0 },
        { "yes", 0 }, { "2", 0 }, { "off", 0 },
    };
    static const struct {
        const char *value;
        int expected;
    } off_cases[] = {
        { "", 0 }, { "1", 1 }, { "true", 0 }, { "yes", 0 }, { "2", 0 },
    };

    modem_freedv_set_acq_fold(1);
    for (unsigned i = 0; i < sizeof(on_cases) / sizeof(on_cases[0]); i++) {
        setenv("MERCURY_RX_ACQ_FOLD", on_cases[i].value, 1);
        TEST_ASSERT_EQUAL_INT(on_cases[i].expected,
                              modem_freedv_acq_fold_setting());
    }

    modem_freedv_set_acq_fold(0);
    for (unsigned i = 0; i < sizeof(off_cases) / sizeof(off_cases[0]); i++) {
        setenv("MERCURY_RX_ACQ_FOLD", off_cases[i].value, 1);
        TEST_ASSERT_EQUAL_INT(off_cases[i].expected,
                              modem_freedv_acq_fold_setting());
    }

    unsetenv("MERCURY_RX_ACQ_FOLD");
    modem_freedv_set_acq_fold(0);
}

static void fill_noise_and_burst(short *chunk, int nin, const struct OFDM *o, int step)
{
    for (int k = 0; k < nin; k++)
        chunk[k] = (short)(300.0 * gauss());
    if ((step % 4) == 2 && o->tx_preamble != NULL) {
        int n = o->samplesperframe < nin ? o->samplesperframe : nin;
        for (int k = 0; k < n; k++) {
            double v = (double)chunk[k] + 0.15 * (double)o->tx_preamble[k].real;
            if (v > 32767.0) v = 32767.0;
            if (v < -32768.0) v = -32768.0;
            chunk[k] = (short)v;
        }
    }
}

static void assert_search_bitwise_equal(const struct OFDM *a, const struct OFDM *b)
{
    TEST_ASSERT_EQUAL_INT(a->ct_est, b->ct_est);
    TEST_ASSERT_EQUAL_INT(0, memcmp(&a->foff_est_hz, &b->foff_est_hz, sizeof(float)));
    TEST_ASSERT_EQUAL_INT(0, memcmp(&a->timing_mx, &b->timing_mx, sizeof(float)));
}

static void test_enabled_runs_fold_on_noise(void)
{
    unsetenv("MERCURY_RX_ACQ_FOLD");
    modem_freedv_set_acq_fold(1);
    void *c = BE->open(FREEDV_MODE_DATAC16);
    TEST_ASSERT_NOT_NULL(c);
    BE->configure(c, 1, 0);
    struct freedv *f = (struct freedv *)c;
    TEST_ASSERT_EQUAL_INT(1, freedv_get_acq_fold_enable(f));
    feed_noise_frames(f, 40);
    TEST_ASSERT_TRUE(f->ofdm->acq_fold_used > 0);
    BE->close(c);
    modem_freedv_set_acq_fold(0);
}

static size_t checked_fold_bytes(struct freedv *f)
{
    struct OFDM *o = f->ofdm;
    size_t bytes = freedv_get_acq_fold_bytes(f);
    size_t expected_buf;

    TEST_ASSERT_TRUE(o->acq_fold_tstep > 0);
    expected_buf = sizeof(kiss_fft_cpx) *
                   (size_t)(2 * o->acq_fold_nfft +
                            2 * (o->acq_fold_nfft / o->acq_fold_tstep));
    TEST_ASSERT_TRUE(bytes == o->acq_fold_inv_bytes + o->acq_fold_buf_bytes);
    TEST_ASSERT_TRUE(o->acq_fold_buf_bytes == expected_buf);
    return bytes;
}

static void test_log_line_counts(void)
{
    static const int modes[] = {
        FREEDV_MODE_DATAC16, FREEDV_MODE_DATAC15, FREEDV_MODE_DATAC1
    };
    void *ctx[6] = {NULL};
    char line[256];
    char expected[256];
    size_t bytes = 0;
    int ret;

    unsetenv("MERCURY_RX_ACQ_FOLD");
    modem_freedv_set_acq_fold(1);
    for (int i = 0; i < 3; i++) {
        ctx[i] = BE->open(modes[i]);
        TEST_ASSERT_NOT_NULL(ctx[i]);
        TEST_ASSERT_EQUAL_INT(1,
            freedv_get_acq_fold_enable((struct freedv *)ctx[i]));
        bytes += checked_fold_bytes((struct freedv *)ctx[i]);
    }

    modem_freedv_set_acq_fold(0);
    ctx[3] = BE->open(FREEDV_MODE_DATAC3);
    TEST_ASSERT_NOT_NULL(ctx[3]);
    TEST_ASSERT_EQUAL_INT(0,
        freedv_get_acq_fold_enable((struct freedv *)ctx[3]));
    ctx[4] = BE->open(FREEDV_MODE_FSK_LDPC);
    TEST_ASSERT_NOT_NULL(ctx[4]);
    ctx[5] = NULL;

    ret = modem_freedv_acq_fold_log_line(ctx, 6, line, sizeof(line));
    TEST_ASSERT_EQUAL_INT(1, ret);
    TEST_ASSERT_TRUE(bytes > 0);
    snprintf(expected, sizeof(expected),
             "acquisition fold on: enabled on 3 of 4 OFDM receiver instances "
             "in the pool, 1 declined, %zu bytes of heap for it", bytes);
    TEST_ASSERT_EQUAL_STRING(expected, line);

    ret = modem_freedv_acq_fold_log_line(ctx, 3, line, sizeof(line));
    TEST_ASSERT_EQUAL_INT(0, ret);
    snprintf(expected, sizeof(expected),
             "acquisition fold on: enabled on 3 of 3 OFDM receiver instances "
             "in the pool, 0 declined, %zu bytes of heap for it", bytes);
    TEST_ASSERT_EQUAL_STRING(expected, line);

    for (int i = 0; i < 5; i++)
        BE->close(ctx[i]);
}

static void run_paired_search(struct freedv *a, struct freedv *b,
                              short *chunk, int cap, int step)
{
    int nin = ofdm_get_nin(a->ofdm);
    TEST_ASSERT_EQUAL_INT(nin, ofdm_get_nin(b->ofdm));
    TEST_ASSERT_TRUE(nin <= cap);
    fill_noise_and_burst(chunk, nin, a->ofdm, step);
    ofdm_sync_search_shorts(a->ofdm, chunk, 1.0f);
    ofdm_sync_search_shorts(b->ofdm, chunk, 1.0f);
}

static void test_lazy_stock_transforms(void)
{
    short chunk[32768];
    struct freedv *f = freedv_open(FREEDV_MODE_DATAC16);
    struct freedv *f2 = freedv_open(FREEDV_MODE_DATAC16);
    TEST_ASSERT_NOT_NULL(f);
    TEST_ASSERT_NOT_NULL(f2);
    freedv_set_frames_per_burst(f, 1);
    freedv_set_frames_per_burst(f2, 1);
    TEST_ASSERT_EQUAL_INT(1, freedv_set_acq_fold_enable(f, 1));
    TEST_ASSERT_EQUAL_INT(0, freedv_set_acq_fold_enable(f2, 0));

    /* Enabling fold must not eagerly allocate stock search transforms before
     * RX actually runs, so TX-only or idle instances avoid paying for them. */
    TEST_ASSERT_NULL(f->ofdm->acq_buf);
    TEST_ASSERT_NULL(f->ofdm->acq_fwd);
    TEST_ASSERT_NULL(f->ofdm->acq_inv);
    TEST_ASSERT_NOT_NULL(f->ofdm->acq_fold_buf);
    TEST_ASSERT_NOT_NULL(f->ofdm->acq_fold_inv);
    TEST_ASSERT_TRUE(freedv_get_acq_fold_bytes(f) > 0);

    run_paired_search(f, f2, chunk, (int)(sizeof(chunk) / sizeof(chunk[0])), 2);

    TEST_ASSERT_NOT_NULL(f->ofdm->acq_buf);
    TEST_ASSERT_NOT_NULL(f->ofdm->acq_fwd);
    TEST_ASSERT_NOT_NULL(f->ofdm->acq_inv);
    TEST_ASSERT_NOT_NULL(f->ofdm->acq_fold_buf);
    TEST_ASSERT_NOT_NULL(f->ofdm->acq_fold_inv);
    TEST_ASSERT_EQUAL_UINT(1, (unsigned)f->ofdm->acq_fold_used);

    TEST_ASSERT_NOT_NULL(f2->ofdm->acq_buf);
    TEST_ASSERT_NOT_NULL(f2->ofdm->acq_fwd);
    TEST_ASSERT_NOT_NULL(f2->ofdm->acq_inv);
    TEST_ASSERT_NULL(f2->ofdm->acq_fold_buf);
    TEST_ASSERT_NULL(f2->ofdm->acq_fold_inv);

    freedv_close(f);
    freedv_close(f2);
}

static void test_alloc_failure(void)
{
    /* The setter allocates only the two fold-owned buffers; if either fails,
     * it must roll back cleanly and leave the instance on the stock path. */
    for (int fail_at = 1; fail_at <= 2; fail_at++) {
        struct freedv *f = freedv_open(FREEDV_MODE_DATAC16);
        TEST_ASSERT_NOT_NULL(f);
        freedv_set_frames_per_burst(f, 1);
        ofdm_acq_fold_test_fail_alloc(f->ofdm, fail_at);
        int ret = freedv_set_acq_fold_enable(f, 1);
        int en = freedv_get_acq_fold_enable(f);
        size_t bytes = freedv_get_acq_fold_bytes(f);
        TEST_ASSERT_EQUAL_INT(0, ret);
        TEST_ASSERT_EQUAL_INT(0, en);
        TEST_ASSERT_EQUAL_UINT(0, (unsigned)bytes);
        feed_noise_frames(f, 40);
        unsigned long used = f->ofdm->acq_fold_used;
        printf("alloc_fail(setter %d): ret=%d en=%d bytes=%zu fold_used=%lu\n",
               fail_at, ret, en, bytes, used);
        TEST_ASSERT_EQUAL_UINT(0, (unsigned)used);
        TEST_ASSERT_NULL(f->ofdm->acq_fold_buf);
        TEST_ASSERT_NULL(f->ofdm->acq_fold_inv);
        freedv_close(f);
    }

    /* Stock transforms are allocated lazily on the first search; a failure at
     * any of those allocations must decline that search to the stock
     * fallback with identical results, then recover once the seam is spent. */
    short chunk[32768];
#ifdef HAVE_FFTW3F
    const int stock_allocations = 4; /* workspace and three bound plans */
#else
    const int stock_allocations = 3; /* two plans and workspace */
#endif
    for (int fail_at = 1; fail_at <= stock_allocations; fail_at++) {
        struct freedv *f_on = freedv_open(FREEDV_MODE_DATAC16);
        struct freedv *f_off = freedv_open(FREEDV_MODE_DATAC16);
        TEST_ASSERT_NOT_NULL(f_on);
        TEST_ASSERT_NOT_NULL(f_off);
        freedv_set_frames_per_burst(f_on, 1);
        freedv_set_frames_per_burst(f_off, 1);
        TEST_ASSERT_EQUAL_INT(1, freedv_set_acq_fold_enable(f_on, 1));
        TEST_ASSERT_EQUAL_INT(0, freedv_set_acq_fold_enable(f_off, 0));

        ofdm_acq_fold_test_fail_alloc(f_on->ofdm, fail_at);
        run_paired_search(f_on, f_off, chunk,
                          (int)(sizeof(chunk) / sizeof(chunk[0])), 2);
        TEST_ASSERT_EQUAL_UINT(1, (unsigned)freedv_get_acq_fold_declined(f_on));
        TEST_ASSERT_EQUAL_UINT(0, (unsigned)f_on->ofdm->acq_fold_used);
        assert_search_bitwise_equal(f_on->ofdm, f_off->ofdm);

        for (int i = 0; i < 20; i++) {
            run_paired_search(f_on, f_off, chunk,
                              (int)(sizeof(chunk) / sizeof(chunk[0])), i);
            assert_search_bitwise_equal(f_on->ofdm, f_off->ofdm);
        }

        unsigned long used = f_on->ofdm->acq_fold_used;
        unsigned long decl = freedv_get_acq_fold_declined(f_on);
        printf("alloc_fail(search %d): declined=%lu fold_used=%lu\n",
               fail_at, decl, used);
        TEST_ASSERT_EQUAL_UINT(20, (unsigned)used);
        TEST_ASSERT_EQUAL_UINT(1, (unsigned)decl);

        freedv_close(f_on);
        freedv_close(f_off);
    }

    struct freedv *f = freedv_open(FREEDV_MODE_DATAC16);
    TEST_ASSERT_NOT_NULL(f);
    freedv_set_frames_per_burst(f, 1);
    ofdm_acq_fold_test_fail_alloc(f->ofdm, 100);
    int ret = freedv_set_acq_fold_enable(f, 1);
    ofdm_acq_fold_test_fail_alloc(f->ofdm, 0);
    int en = freedv_get_acq_fold_enable(f);
    size_t bytes = freedv_get_acq_fold_bytes(f);
    feed_noise_frames(f, 40);
    unsigned long used = f->ofdm->acq_fold_used;
    printf("alloc_fail(100): ret=%d en=%d bytes=%zu fold_used=%lu\n",
           ret, en, bytes, used);
    TEST_ASSERT_EQUAL_INT(1, ret);
    TEST_ASSERT_EQUAL_INT(1, en);
    TEST_ASSERT_TRUE(bytes > 0);
    TEST_ASSERT_TRUE(used > 0);
    freedv_close(f);
}

static double seq_gain_for_rms(const COMP *seq, int npsam, double target_rms)
{
    if (seq == NULL || npsam <= 0)
        return 1.0;
    double sum_sq = 0.0;
    for (int k = 0; k < npsam; k++) {
        double r = (double)seq[k].real;
        sum_sq += r * r;
    }
    double rms = sqrt(sum_sq / (double)npsam);
    if (rms <= 0.0)
        return 1.0;
    return target_rms / rms;
}

static void fill_noise_and_sequence(short *chunk, int nin, const COMP *seq,
                                    int npsam, double gain, int step)
{
    for (int k = 0; k < nin; k++)
        chunk[k] = (short)(300.0 * gauss());
    if ((step % 2) == 0 && seq != NULL) {
        int n = npsam < nin ? npsam : nin;
        for (int k = 0; k < n; k++) {
            double v = (double)chunk[k] + gain * (double)seq[k].real;
            if (v > 32767.0) v = 32767.0;
            if (v < -32768.0) v = -32768.0;
            chunk[k] = (short)v;
        }
    }
}

static void assert_coarse_bitwise_equal(const struct OFDM *a,
                                        const struct OFDM *b, int pass)
{
    TEST_ASSERT_EQUAL_INT(a->acq_fold_coarse_t[pass], b->acq_fold_coarse_t[pass]);
    TEST_ASSERT_EQUAL_INT(0, memcmp(&a->acq_fold_coarse_f[pass],
                                    &b->acq_fold_coarse_f[pass],
                                    sizeof(float)));
    TEST_ASSERT_EQUAL_INT(0, memcmp(&a->acq_fold_coarse_mx[pass],
                                    &b->acq_fold_coarse_mx[pass],
                                    sizeof(float)));
}

static void test_cache_invalidation(void)
{
    short chunk[32768];
    const int cap = (int)(sizeof(chunk) / sizeof(chunk[0]));
    struct freedv *f_on = freedv_open(FREEDV_MODE_DATAC16);
    struct freedv *f_off = freedv_open(FREEDV_MODE_DATAC16);
    struct freedv *f_ref_pre = freedv_open(FREEDV_MODE_DATAC16);
    struct freedv *f_ref_post = freedv_open(FREEDV_MODE_DATAC16);
    TEST_ASSERT_NOT_NULL(f_on);
    TEST_ASSERT_NOT_NULL(f_off);
    TEST_ASSERT_NOT_NULL(f_ref_pre);
    TEST_ASSERT_NOT_NULL(f_ref_post);
    freedv_set_frames_per_burst(f_on, 1);
    freedv_set_frames_per_burst(f_off, 1);
    freedv_set_frames_per_burst(f_ref_pre, 1);
    freedv_set_frames_per_burst(f_ref_post, 1);
    TEST_ASSERT_EQUAL_INT(1, freedv_set_acq_fold_enable(f_on, 1));
    TEST_ASSERT_EQUAL_INT(0, freedv_set_acq_fold_enable(f_off, 0));
    TEST_ASSERT_EQUAL_INT(0, freedv_set_acq_fold_enable(f_ref_pre, 0));
    TEST_ASSERT_EQUAL_INT(0, freedv_set_acq_fold_enable(f_ref_post, 0));
    TEST_ASSERT_TRUE(f_on->ofdm->postambledetectoren);
    TEST_ASSERT_TRUE(f_off->ofdm->postambledetectoren);
    TEST_ASSERT_TRUE(f_ref_pre->ofdm->postambledetectoren);
    TEST_ASSERT_TRUE(f_ref_post->ofdm->postambledetectoren);

    /* Feed all instances the exact same chunks so their search histories, nin,
     * and receive buffers evolve identically. Keep fold off on f_ref_pre and
     * f_ref_post so their fold caches are never filled with the old spectra,
     * while f_on warms both its preamble and postamble fold caches. */
    for (int i = 0; i < 20; i++) {
        int nin = ofdm_get_nin(f_on->ofdm);
        TEST_ASSERT_EQUAL_INT(nin, ofdm_get_nin(f_off->ofdm));
        TEST_ASSERT_EQUAL_INT(nin, ofdm_get_nin(f_ref_pre->ofdm));
        TEST_ASSERT_EQUAL_INT(nin, ofdm_get_nin(f_ref_post->ofdm));
        TEST_ASSERT_TRUE(nin <= cap);
        fill_noise_and_burst(chunk, nin, f_on->ofdm, i);
        ofdm_sync_search_shorts(f_on->ofdm, chunk, 1.0f);
        ofdm_sync_search_shorts(f_off->ofdm, chunk, 1.0f);
        ofdm_sync_search_shorts(f_ref_pre->ofdm, chunk, 1.0f);
        ofdm_sync_search_shorts(f_ref_post->ofdm, chunk, 1.0f);
        assert_search_bitwise_equal(f_on->ofdm, f_off->ofdm);
    }
    unsigned long used_p1 = f_on->ofdm->acq_fold_used;
    TEST_ASSERT_EQUAL_UINT(20, (unsigned)used_p1);

    /* Regenerate the full preamble in place (same pointer, length, and FFT
     * size) on all instances.  Contents are not part of the cache key, so the
     * fold-enabled f_on must explicitly invalidate both caches.  f_ref_pre
     * starts with empty caches and identical history when fold is enabled. */
    ofdm_generate_preamble(f_on->ofdm, f_on->ofdm->tx_preamble, 5);
    f_on->ofdm->acq_cache_pre.valid = false;
    f_on->ofdm->acq_cache_post.valid = false;
    ofdm_generate_preamble(f_off->ofdm, f_off->ofdm->tx_preamble, 5);
    ofdm_generate_preamble(f_ref_pre->ofdm, f_ref_pre->ofdm->tx_preamble, 5);
    ofdm_generate_preamble(f_ref_post->ofdm, f_ref_post->ofdm->tx_preamble, 5);
    TEST_ASSERT_EQUAL_INT(1, freedv_set_acq_fold_enable(f_ref_pre, 1));

    double gain_pre = seq_gain_for_rms(f_on->ofdm->tx_preamble,
                                       f_on->ofdm->samplesperframe, 4000.0);
    float max_mx0 = 0.0f;
    for (int i = 0; i < 20; i++) {
        int nin = ofdm_get_nin(f_on->ofdm);
        TEST_ASSERT_EQUAL_INT(nin, ofdm_get_nin(f_off->ofdm));
        TEST_ASSERT_EQUAL_INT(nin, ofdm_get_nin(f_ref_pre->ofdm));
        TEST_ASSERT_EQUAL_INT(nin, ofdm_get_nin(f_ref_post->ofdm));
        TEST_ASSERT_TRUE(nin <= cap);
        fill_noise_and_sequence(chunk, nin, f_on->ofdm->tx_preamble,
                                f_on->ofdm->samplesperframe, gain_pre, i);
        unsigned long prev_used = f_on->ofdm->acq_fold_used;
        ofdm_sync_search_shorts(f_on->ofdm, chunk, 1.0f);
        ofdm_sync_search_shorts(f_off->ofdm, chunk, 1.0f);
        ofdm_sync_search_shorts(f_ref_pre->ofdm, chunk, 1.0f);
        ofdm_sync_search_shorts(f_ref_post->ofdm, chunk, 1.0f);
        assert_search_bitwise_equal(f_on->ofdm, f_off->ofdm);
        assert_coarse_bitwise_equal(f_on->ofdm, f_ref_pre->ofdm, 0);
        TEST_ASSERT_EQUAL_UINT(1, (unsigned)(f_on->ofdm->acq_fold_used - prev_used));
        if (f_ref_pre->ofdm->acq_fold_coarse_mx[0] > max_mx0)
            max_mx0 = f_ref_pre->ofdm->acq_fold_coarse_mx[0];
    }
    unsigned long used_p2 = f_on->ofdm->acq_fold_used;

    /* Repeat in-place replacement for the postamble across all instances,
     * invalidating both caches on each instance whose fold is already on.
     * f_ref_post starts with empty caches when its fold is enabled. */
    ofdm_generate_preamble(f_on->ofdm, f_on->ofdm->tx_postamble, 7);
    f_on->ofdm->acq_cache_pre.valid = false;
    f_on->ofdm->acq_cache_post.valid = false;
    ofdm_generate_preamble(f_off->ofdm, f_off->ofdm->tx_postamble, 7);
    ofdm_generate_preamble(f_ref_pre->ofdm, f_ref_pre->ofdm->tx_postamble, 7);
    f_ref_pre->ofdm->acq_cache_pre.valid = false;
    f_ref_pre->ofdm->acq_cache_post.valid = false;
    ofdm_generate_preamble(f_ref_post->ofdm, f_ref_post->ofdm->tx_postamble, 7);
    TEST_ASSERT_EQUAL_INT(1, freedv_set_acq_fold_enable(f_ref_post, 1));

    double gain_post = seq_gain_for_rms(f_on->ofdm->tx_postamble,
                                        f_on->ofdm->samplesperframe, 4000.0);
    float max_mx1 = 0.0f;
    for (int i = 0; i < 20; i++) {
        int nin = ofdm_get_nin(f_on->ofdm);
        TEST_ASSERT_EQUAL_INT(nin, ofdm_get_nin(f_off->ofdm));
        TEST_ASSERT_EQUAL_INT(nin, ofdm_get_nin(f_ref_pre->ofdm));
        TEST_ASSERT_EQUAL_INT(nin, ofdm_get_nin(f_ref_post->ofdm));
        TEST_ASSERT_TRUE(nin <= cap);
        fill_noise_and_sequence(chunk, nin, f_on->ofdm->tx_postamble,
                                f_on->ofdm->samplesperframe, gain_post, i);
        unsigned long prev_used = f_on->ofdm->acq_fold_used;
        ofdm_sync_search_shorts(f_on->ofdm, chunk, 1.0f);
        ofdm_sync_search_shorts(f_off->ofdm, chunk, 1.0f);
        ofdm_sync_search_shorts(f_ref_pre->ofdm, chunk, 1.0f);
        ofdm_sync_search_shorts(f_ref_post->ofdm, chunk, 1.0f);
        assert_search_bitwise_equal(f_on->ofdm, f_off->ofdm);
        assert_coarse_bitwise_equal(f_on->ofdm, f_ref_post->ofdm, 0);
        assert_coarse_bitwise_equal(f_on->ofdm, f_ref_post->ofdm, 1);
        TEST_ASSERT_EQUAL_UINT(1, (unsigned)(f_on->ofdm->acq_fold_used - prev_used));
        if (f_ref_post->ofdm->acq_fold_coarse_mx[1] > max_mx1)
            max_mx1 = f_ref_post->ofdm->acq_fold_coarse_mx[1];
    }

    printf("cache_invalidation: used_p1=%lu used_p2=%lu used_p3=%lu ref_pre_used=%lu ref_post_used=%lu max_mx0=%.6f max_mx1=%.6f\n",
           used_p1, used_p2, f_on->ofdm->acq_fold_used,
           f_ref_pre->ofdm->acq_fold_used, f_ref_post->ofdm->acq_fold_used,
           (double)max_mx0, (double)max_mx1);

    TEST_ASSERT_TRUE_MESSAGE(max_mx0 > 0.3f,
        "new preamble bursts must produce a strong coarse correlation peak above noise");
    TEST_ASSERT_TRUE_MESSAGE(max_mx1 > 0.3f,
        "new postamble bursts must produce a strong coarse correlation peak above noise");

    freedv_close(f_on);
    freedv_close(f_off);
    freedv_close(f_ref_pre);
    freedv_close(f_ref_post);
}

static void test_cache_reuse_without_invalidation(void)
{
    short chunk[32768];
    const int cap = (int)(sizeof(chunk) / sizeof(chunk[0]));
    struct freedv *f_stale = freedv_open(FREEDV_MODE_DATAC16);
    struct freedv *f_stock = freedv_open(FREEDV_MODE_DATAC16);
    struct freedv *f_reference = freedv_open(FREEDV_MODE_DATAC16);
    struct freedv *f_fresh = freedv_open(FREEDV_MODE_DATAC16);
    TEST_ASSERT_NOT_NULL(f_stale);
    TEST_ASSERT_NOT_NULL(f_stock);
    TEST_ASSERT_NOT_NULL(f_reference);
    TEST_ASSERT_NOT_NULL(f_fresh);
    freedv_set_frames_per_burst(f_stale, 1);
    freedv_set_frames_per_burst(f_stock, 1);
    freedv_set_frames_per_burst(f_reference, 1);
    freedv_set_frames_per_burst(f_fresh, 1);
    TEST_ASSERT_EQUAL_INT(1, freedv_set_acq_fold_enable(f_stale, 1));
    TEST_ASSERT_EQUAL_INT(0, freedv_set_acq_fold_enable(f_stock, 0));
    TEST_ASSERT_EQUAL_INT(1, freedv_set_acq_fold_enable(f_reference, 1));
    TEST_ASSERT_EQUAL_INT(1, freedv_set_acq_fold_enable(f_fresh, 1));

    /* Warm both fold caches with identical audio and search histories. */
    for (int i = 0; i < 4; i++) {
        int nin = ofdm_get_nin(f_stale->ofdm);
        TEST_ASSERT_EQUAL_INT(nin, ofdm_get_nin(f_stock->ofdm));
        TEST_ASSERT_EQUAL_INT(nin, ofdm_get_nin(f_reference->ofdm));
        TEST_ASSERT_EQUAL_INT(nin, ofdm_get_nin(f_fresh->ofdm));
        TEST_ASSERT_TRUE(nin <= cap);
        fill_noise_and_burst(chunk, nin, f_stale->ofdm, i);
        ofdm_sync_search_shorts(f_stale->ofdm, chunk, 1.0f);
        ofdm_sync_search_shorts(f_stock->ofdm, chunk, 1.0f);
        ofdm_sync_search_shorts(f_reference->ofdm, chunk, 1.0f);
        ofdm_sync_search_shorts(f_fresh->ofdm, chunk, 1.0f);
    }
    TEST_ASSERT_TRUE(f_stale->ofdm->acq_cache_pre.valid);
    TEST_ASSERT_TRUE(f_reference->ofdm->acq_cache_pre.valid);

    /* This pins the documented cache contract, not a behaviour anyone should
     * rely on: an unannounced in-place change keeps using the old spectrum. */
    ofdm_generate_preamble(f_stale->ofdm, f_stale->ofdm->tx_preamble, 5);
    ofdm_generate_preamble(f_stock->ofdm, f_stock->ofdm->tx_preamble, 5);
    ofdm_generate_preamble(f_fresh->ofdm, f_fresh->ofdm->tx_preamble, 5);
    /* The fresh instance follows the documented contract and announces the
     * same in-place change, so its next search uses the changed template. */
    f_fresh->ofdm->acq_cache_pre.valid = false;
    f_fresh->ofdm->acq_cache_post.valid = false;

    double gain = seq_gain_for_rms(f_stale->ofdm->tx_preamble,
                                   f_stale->ofdm->samplesperframe, 4000.0);
    int nin = ofdm_get_nin(f_stale->ofdm);
    TEST_ASSERT_EQUAL_INT(nin, ofdm_get_nin(f_stock->ofdm));
    TEST_ASSERT_EQUAL_INT(nin, ofdm_get_nin(f_reference->ofdm));
    TEST_ASSERT_EQUAL_INT(nin, ofdm_get_nin(f_fresh->ofdm));
    TEST_ASSERT_TRUE(nin <= cap);
    fill_noise_and_sequence(chunk, nin, f_stale->ofdm->tx_preamble,
                            f_stale->ofdm->samplesperframe, gain, 0);
    unsigned long stale_used = f_stale->ofdm->acq_fold_used;
    unsigned long reference_used = f_reference->ofdm->acq_fold_used;
    unsigned long fresh_used = f_fresh->ofdm->acq_fold_used;

    /* The stock twin gets the same template change and audio.  No stock/fold
     * equivalence is asserted in this deliberate contract violation. */
    ofdm_sync_search_shorts(f_stale->ofdm, chunk, 1.0f);
    ofdm_sync_search_shorts(f_stock->ofdm, chunk, 1.0f);
    ofdm_sync_search_shorts(f_reference->ofdm, chunk, 1.0f);
    ofdm_sync_search_shorts(f_fresh->ofdm, chunk, 1.0f);

    TEST_ASSERT_EQUAL_UINT(1,
        (unsigned)(f_stale->ofdm->acq_fold_used - stale_used));
    TEST_ASSERT_EQUAL_UINT(1,
        (unsigned)(f_reference->ofdm->acq_fold_used - reference_used));
    TEST_ASSERT_EQUAL_UINT(1,
        (unsigned)(f_fresh->ofdm->acq_fold_used - fresh_used));
    TEST_ASSERT_TRUE(f_stale->ofdm->acq_cache_pre.valid);

    /* Compare only the coarse pick: the metric is normalised by the current
     * template's energy, which differs between stale and reference. */
    TEST_ASSERT_EQUAL_INT(f_stale->ofdm->acq_fold_coarse_t[0],
                          f_reference->ofdm->acq_fold_coarse_t[0]);
    TEST_ASSERT_EQUAL_INT(0, memcmp(&f_stale->ofdm->acq_fold_coarse_f[0],
                                    &f_reference->ofdm->acq_fold_coarse_f[0],
                                    sizeof(float)));

    /* The audio contains the changed template, which only the fresh spectrum
     * sees, so at least one component of its coarse pick must differ. */
    TEST_ASSERT_TRUE_MESSAGE(
        f_stale->ofdm->acq_fold_coarse_t[0] !=
            f_fresh->ofdm->acq_fold_coarse_t[0] ||
        memcmp(&f_stale->ofdm->acq_fold_coarse_f[0],
               &f_fresh->ofdm->acq_fold_coarse_f[0],
               sizeof(float)) != 0,
        "fresh spectrum must produce a different coarse pick");

    freedv_close(f_stale);
    freedv_close(f_stock);
    freedv_close(f_reference);
    freedv_close(f_fresh);
}

static void test_nfft_change(void)
{
    short chunk[32768];
    struct freedv *f_on = freedv_open(FREEDV_MODE_DATAC16);
    struct freedv *f_off = freedv_open(FREEDV_MODE_DATAC16);
    TEST_ASSERT_NOT_NULL(f_on);
    TEST_ASSERT_NOT_NULL(f_off);
    freedv_set_frames_per_burst(f_on, 1);
    freedv_set_frames_per_burst(f_off, 1);
    TEST_ASSERT_EQUAL_INT(1, freedv_set_acq_fold_enable(f_on, 1));
    TEST_ASSERT_EQUAL_INT(0, freedv_set_acq_fold_enable(f_off, 0));

    for (int i = 0; i < 20; i++) {
        int nin = ofdm_get_nin(f_on->ofdm);
        TEST_ASSERT_EQUAL_INT(nin, ofdm_get_nin(f_off->ofdm));
        TEST_ASSERT_TRUE(nin <= (int)(sizeof(chunk) / sizeof(chunk[0])));
        fill_noise_and_burst(chunk, nin, f_on->ofdm, i);
        ofdm_sync_search_shorts(f_on->ofdm, chunk, 1.0f);
        ofdm_sync_search_shorts(f_off->ofdm, chunk, 1.0f);
        assert_search_bitwise_equal(f_on->ofdm, f_off->ofdm);
    }

    int nfft_before = f_on->ofdm->acq_nfft;
    unsigned long used_before = f_on->ofdm->acq_fold_used;
    unsigned long decl_before = freedv_get_acq_fold_declined(f_on);

    ofdm_set_freq_search_step(f_on->ofdm, 10.0f);
    ofdm_set_freq_search_step(f_off->ofdm, 10.0f);

    for (int i = 20; i < 40; i++) {
        int nin = ofdm_get_nin(f_on->ofdm);
        TEST_ASSERT_EQUAL_INT(nin, ofdm_get_nin(f_off->ofdm));
        TEST_ASSERT_TRUE(nin <= (int)(sizeof(chunk) / sizeof(chunk[0])));
        fill_noise_and_burst(chunk, nin, f_on->ofdm, i);
        ofdm_sync_search_shorts(f_on->ofdm, chunk, 1.0f);
        ofdm_sync_search_shorts(f_off->ofdm, chunk, 1.0f);
        assert_search_bitwise_equal(f_on->ofdm, f_off->ofdm);
    }

    int nfft_after = f_on->ofdm->acq_nfft;
    unsigned long used_delta = f_on->ofdm->acq_fold_used - used_before;
    unsigned long decl_delta = freedv_get_acq_fold_declined(f_on) - decl_before;
    printf("nfft_change: nfft %d->%d (used_delta=%lu, declined_delta=%lu)\n",
           nfft_before, nfft_after, used_delta, decl_delta);

    /* A 10 Hz step makes an exact 2400-point transform, covering the
     * 1760-sample window, a multiple of the coarse timing step, with every
     * hypothesis on a bin, so the fold rebuilds its buffers at the new size
     * and runs on every search. */
    TEST_ASSERT_EQUAL_INT(2400, nfft_after);
    TEST_ASSERT_EQUAL_UINT(20, (unsigned)used_delta);
    TEST_ASSERT_EQUAL_UINT(0, (unsigned)decl_delta);

    freedv_close(f_on);
    freedv_close(f_off);
}

static void test_unaligned_grid(void)
{
    /* On a grid whose hypotheses are not on transform bins, two hypotheses
     * share a bin and tie exactly, so which label wins depends on the
     * compiler's floating-point evaluation; the fold must decline such a grid. */
    short chunk[32768];
    const int cap = (int)(sizeof(chunk) / sizeof(chunk[0]));

    struct freedv *f_on = freedv_open(FREEDV_MODE_DATAC16);
    struct freedv *f_off = freedv_open(FREEDV_MODE_DATAC16);
    TEST_ASSERT_NOT_NULL(f_on);
    TEST_ASSERT_NOT_NULL(f_off);
    freedv_set_frames_per_burst(f_on, 1);
    freedv_set_frames_per_burst(f_off, 1);
    TEST_ASSERT_EQUAL_INT(1, freedv_set_acq_fold_enable(f_on, 1));
    TEST_ASSERT_EQUAL_INT(0, freedv_set_acq_fold_enable(f_off, 0));

    for (int i = 0; i < 20; i++) {
        run_paired_search(f_on, f_off, chunk, cap, i);
        assert_search_bitwise_equal(f_on->ofdm, f_off->ofdm);
    }
    unsigned long u1 = f_on->ofdm->acq_fold_used;
    unsigned long d1 = freedv_get_acq_fold_declined(f_on);
    TEST_ASSERT_EQUAL_UINT(20, (unsigned)u1);
    TEST_ASSERT_EQUAL_UINT(0, (unsigned)d1);

    ofdm_set_freq_search_step(f_on->ofdm, 4.0f);
    ofdm_set_freq_search_step(f_off->ofdm, 4.0f);
    for (int i = 20; i < 40; i++) {
        run_paired_search(f_on, f_off, chunk, cap, i);
        assert_search_bitwise_equal(f_on->ofdm, f_off->ofdm);
    }
    unsigned long u2 = f_on->ofdm->acq_fold_used - u1;
    unsigned long d2 = freedv_get_acq_fold_declined(f_on) - d1;
    TEST_ASSERT_EQUAL_UINT(0, (unsigned)u2);
    TEST_ASSERT_EQUAL_UINT(20, (unsigned)d2);
    freedv_close(f_on);
    freedv_close(f_off);

    struct freedv *f_pre = freedv_open(FREEDV_MODE_DATAC16);
    TEST_ASSERT_NOT_NULL(f_pre);
    freedv_set_frames_per_burst(f_pre, 1);
    ofdm_set_freq_search_step(f_pre->ofdm, 4.0f);
    int ret_pre = freedv_set_acq_fold_enable(f_pre, 1);
    int en_pre = freedv_get_acq_fold_enable(f_pre);
    size_t bytes_pre = freedv_get_acq_fold_bytes(f_pre);
    TEST_ASSERT_EQUAL_INT(0, ret_pre);
    TEST_ASSERT_EQUAL_INT(0, en_pre);
    TEST_ASSERT_EQUAL_UINT(0, (unsigned)bytes_pre);
    freedv_close(f_pre);

    f_on = freedv_open(FREEDV_MODE_DATAC16);
    f_off = freedv_open(FREEDV_MODE_DATAC16);
    TEST_ASSERT_NOT_NULL(f_on);
    TEST_ASSERT_NOT_NULL(f_off);
    freedv_set_frames_per_burst(f_on, 1);
    freedv_set_frames_per_burst(f_off, 1);
    ofdm_set_freq_search_step(f_on->ofdm, 4.0f);
    ofdm_set_freq_search_step(f_off->ofdm, 4.0f);
    f_on->ofdm->fmin = -48.0f;
    f_on->ofdm->fmax = 48.0f;
    f_off->ofdm->fmin = -48.0f;
    f_off->ofdm->fmax = 48.0f;
    TEST_ASSERT_EQUAL_INT(1, freedv_set_acq_fold_enable(f_on, 1));
    TEST_ASSERT_EQUAL_INT(0, freedv_set_acq_fold_enable(f_off, 0));

    for (int i = 0; i < 20; i++) {
        run_paired_search(f_on, f_off, chunk, cap, i);
        assert_search_bitwise_equal(f_on->ofdm, f_off->ofdm);
    }
    unsigned long u3 = f_on->ofdm->acq_fold_used;
    unsigned long d3 = freedv_get_acq_fold_declined(f_on);
    TEST_ASSERT_EQUAL_UINT(20, (unsigned)u3);
    TEST_ASSERT_EQUAL_UINT(0, (unsigned)d3);

    printf("unaligned_grid: unaligned=(%lu,%lu) pre_setter=%d aligned=(%lu,%lu)\n",
           u2, d2, ret_pre, u3, d3);

    freedv_close(f_on);
    freedv_close(f_off);
}

static void test_search_decline_step(void)
{
    short chunk[32768];
    const int cap = (int)(sizeof(chunk) / sizeof(chunk[0]));
    struct freedv *f_on = freedv_open(FREEDV_MODE_DATAC16);
    struct freedv *f_off = freedv_open(FREEDV_MODE_DATAC16);
    TEST_ASSERT_NOT_NULL(f_on);
    TEST_ASSERT_NOT_NULL(f_off);
    freedv_set_frames_per_burst(f_on, 1);
    freedv_set_frames_per_burst(f_off, 1);
    TEST_ASSERT_EQUAL_INT(1, freedv_set_acq_fold_enable(f_on, 1));
    TEST_ASSERT_EQUAL_INT(0, freedv_set_acq_fold_enable(f_off, 0));

    for (int i = 0; i < 20; i++) {
        run_paired_search(f_on, f_off, chunk, cap, i);
        assert_search_bitwise_equal(f_on->ofdm, f_off->ofdm);
    }
    unsigned long u1 = f_on->ofdm->acq_fold_used;
    unsigned long d1 = freedv_get_acq_fold_declined(f_on);
    TEST_ASSERT_EQUAL_UINT(20, (unsigned)u1);
    TEST_ASSERT_EQUAL_UINT(0, (unsigned)d1);

    /* A 7 Hz step does not divide fs into an integer transform length, so the
     * fold grid precondition fails at search time and falls back to stock. */
    ofdm_set_freq_search_step(f_on->ofdm, 7.0f);
    ofdm_set_freq_search_step(f_off->ofdm, 7.0f);
    for (int i = 20; i < 40; i++) {
        run_paired_search(f_on, f_off, chunk, cap, i);
        assert_search_bitwise_equal(f_on->ofdm, f_off->ofdm);
    }
    unsigned long u2 = f_on->ofdm->acq_fold_used;
    unsigned long d2 = freedv_get_acq_fold_declined(f_on);
    TEST_ASSERT_EQUAL_UINT(0, (unsigned)(u2 - u1));
    TEST_ASSERT_EQUAL_UINT(20, (unsigned)(d2 - d1));

    /* Restoring an exact-divisor step makes the folded search usable again. */
    ofdm_set_freq_search_step(f_on->ofdm, 5.0f);
    ofdm_set_freq_search_step(f_off->ofdm, 5.0f);
    for (int i = 40; i < 60; i++) {
        run_paired_search(f_on, f_off, chunk, cap, i);
        assert_search_bitwise_equal(f_on->ofdm, f_off->ofdm);
    }
    unsigned long u3 = f_on->ofdm->acq_fold_used;
    unsigned long d3 = freedv_get_acq_fold_declined(f_on);
    TEST_ASSERT_EQUAL_UINT(20, (unsigned)(u3 - u2));
    TEST_ASSERT_EQUAL_UINT(0, (unsigned)(d3 - d2));

    printf("search_decline_step: p1=(%lu,%lu) p2=(%lu,%lu) p3=(%lu,%lu)\n",
           u1, d1, u2 - u1, d2 - d1, u3 - u2, d3 - d2);

    freedv_close(f_on);
    freedv_close(f_off);
}

static void test_fft_off_clears_fold(void)
{
    short chunk[32768];
    const int cap = (int)(sizeof(chunk) / sizeof(chunk[0]));
    struct freedv *f_on = freedv_open(FREEDV_MODE_DATAC16);
    struct freedv *f_off = freedv_open(FREEDV_MODE_DATAC16);
    TEST_ASSERT_NOT_NULL(f_on);
    TEST_ASSERT_NOT_NULL(f_off);
    freedv_set_frames_per_burst(f_on, 1);
    freedv_set_frames_per_burst(f_off, 1);
    TEST_ASSERT_EQUAL_INT(1, freedv_set_acq_fold_enable(f_on, 1));
    TEST_ASSERT_EQUAL_INT(0, freedv_set_acq_fold_enable(f_off, 0));

    /* Disabling the FFT acquisition search also clears the fold switch. */
    ofdm_set_acq_fft_enable(f_on->ofdm, false);
    ofdm_set_acq_fft_enable(f_off->ofdm, false);
    TEST_ASSERT_EQUAL_INT(0, freedv_get_acq_fold_enable(f_on));
    for (int i = 0; i < 20; i++) {
        run_paired_search(f_on, f_off, chunk, cap, i);
        assert_search_bitwise_equal(f_on->ofdm, f_off->ofdm);
    }
    TEST_ASSERT_EQUAL_UINT(0, (unsigned)f_on->ofdm->acq_fold_used);
    TEST_ASSERT_EQUAL_UINT(0, (unsigned)freedv_get_acq_fold_declined(f_on));
    TEST_ASSERT_EQUAL_INT(0, freedv_set_acq_fold_enable(f_on, 1));
    TEST_ASSERT_EQUAL_INT(0, freedv_get_acq_fold_enable(f_on));

    /* Re-enabling the FFT search does not re-enable the fold by itself. */
    ofdm_set_acq_fft_enable(f_on->ofdm, true);
    ofdm_set_acq_fft_enable(f_off->ofdm, true);
    TEST_ASSERT_EQUAL_INT(0, freedv_get_acq_fold_enable(f_on));
    for (int i = 20; i < 40; i++) {
        run_paired_search(f_on, f_off, chunk, cap, i);
        assert_search_bitwise_equal(f_on->ofdm, f_off->ofdm);
    }
    TEST_ASSERT_EQUAL_UINT(0, (unsigned)f_on->ofdm->acq_fold_used);
    TEST_ASSERT_EQUAL_UINT(0, (unsigned)freedv_get_acq_fold_declined(f_on));

    TEST_ASSERT_EQUAL_INT(1, freedv_set_acq_fold_enable(f_on, 1));
    TEST_ASSERT_EQUAL_INT(1, freedv_get_acq_fold_enable(f_on));
    for (int i = 40; i < 60; i++) {
        run_paired_search(f_on, f_off, chunk, cap, i);
        assert_search_bitwise_equal(f_on->ofdm, f_off->ofdm);
    }
    TEST_ASSERT_EQUAL_UINT(20, (unsigned)f_on->ofdm->acq_fold_used);
    TEST_ASSERT_EQUAL_UINT(0, (unsigned)freedv_get_acq_fold_declined(f_on));

    freedv_close(f_on);
    freedv_close(f_off);
}

static void test_postamble_off_zeroes_diagnostics(void)
{
    short chunk[32768];
    const int cap = (int)(sizeof(chunk) / sizeof(chunk[0]));
    struct freedv *f_on = freedv_open(FREEDV_MODE_DATAC16);
    struct freedv *f_off = freedv_open(FREEDV_MODE_DATAC16);
    TEST_ASSERT_NOT_NULL(f_on);
    TEST_ASSERT_NOT_NULL(f_off);
    freedv_set_frames_per_burst(f_on, 1);
    freedv_set_frames_per_burst(f_off, 1);
    TEST_ASSERT_EQUAL_INT(1, freedv_set_acq_fold_enable(f_on, 1));
    TEST_ASSERT_EQUAL_INT(0, freedv_set_acq_fold_enable(f_off, 0));

    for (int i = 0; i < 6; i++) {
        run_paired_search(f_on, f_off, chunk, cap, i);
        assert_search_bitwise_equal(f_on->ofdm, f_off->ofdm);
    }
    TEST_ASSERT_TRUE(f_on->ofdm->acq_fold_coarse_mx[1] > 0.0f);

    unsigned long used_before = f_on->ofdm->acq_fold_used;
    f_on->ofdm->postambledetectoren = false;
    f_off->ofdm->postambledetectoren = false;
    for (int i = 6; i < 12; i++) {
        run_paired_search(f_on, f_off, chunk, cap, i);
        assert_search_bitwise_equal(f_on->ofdm, f_off->ofdm);
    }
    TEST_ASSERT_EQUAL_UINT(6,
        (unsigned)(f_on->ofdm->acq_fold_used - used_before));

    float zero = 0.0f;
    TEST_ASSERT_EQUAL_INT(0, f_on->ofdm->acq_fold_coarse_t[1]);
    TEST_ASSERT_EQUAL_INT(0, memcmp(&f_on->ofdm->acq_fold_coarse_f[1],
                                    &zero, sizeof(float)));
    TEST_ASSERT_EQUAL_INT(0, memcmp(&f_on->ofdm->acq_fold_coarse_mx[1],
                                    &zero, sizeof(float)));

    freedv_close(f_on);
    freedv_close(f_off);
}

static void test_per_mode_table(void)
{
    static const struct {
        const char *name;
        int mode;
    } table[] = {
#ifdef FREEDV_MODE_DATAC16
        { "DATAC16",  FREEDV_MODE_DATAC16  },
#endif
#ifdef FREEDV_MODE_DATAC15
        { "DATAC15",  FREEDV_MODE_DATAC15  },
#endif
#ifdef FREEDV_MODE_DATAC13
        { "DATAC13",  FREEDV_MODE_DATAC13  },
#endif
#ifdef FREEDV_MODE_DATAC4
        { "DATAC4",   FREEDV_MODE_DATAC4   },
#endif
#ifdef FREEDV_MODE_DATAC3
        { "DATAC3",   FREEDV_MODE_DATAC3   },
#endif
#ifdef FREEDV_MODE_DATAC1
        { "DATAC1",   FREEDV_MODE_DATAC1   },
#endif
#ifdef FREEDV_MODE_DATAC17
        { "DATAC17",  FREEDV_MODE_DATAC17  },
#endif
#ifdef FREEDV_MODE_QAM16C2
        { "QAM16C2",  FREEDV_MODE_QAM16C2  },
#endif
#ifdef FREEDV_MODE_QAM64C2
        { "QAM64C2",  FREEDV_MODE_QAM64C2  },
#endif
#ifdef FREEDV_MODE_DATAC17W
        { "DATAC17W", FREEDV_MODE_DATAC17W },
#endif
#ifdef FREEDV_MODE_QAM16C2W
        { "QAM16C2W", FREEDV_MODE_QAM16C2W },
#endif
#ifdef FREEDV_MODE_QAM64C2W
        { "QAM64C2W", FREEDV_MODE_QAM64C2W },
#endif
#ifdef FREEDV_MODE_DATAN1
        { "DATAN1",   FREEDV_MODE_DATAN1   },
#endif
#ifdef FREEDV_MODE_QAM16N1
        { "QAM16N1",  FREEDV_MODE_QAM16N1  },
#endif
#ifdef FREEDV_MODE_QAM16N2
        { "QAM16N2",  FREEDV_MODE_QAM16N2  },
#endif
    };

    short chunk[32768];
    printf("%-10s %8s %8s %5s %6s %9s %10s\n",
           "mode", "spf", "nfft5", "tstep", "setter", "fold_used", "fold_bytes");
    for (unsigned i = 0; i < sizeof(table) / sizeof(table[0]); i++) {
        struct freedv *f = freedv_open(table[i].mode);
        TEST_ASSERT_NOT_NULL(f);
        freedv_set_frames_per_burst(f, 1);
        int ret = freedv_set_acq_fold_enable(f, 1);

        int nfft5 = 0;
        for (int s = 0; s < 40; s++) {
            int nin = ofdm_get_nin(f->ofdm);
            TEST_ASSERT_TRUE(nin <= (int)(sizeof(chunk) / sizeof(chunk[0])));
            for (int k = 0; k < nin; k++)
                chunk[k] = (short)(300.0 * gauss());
            ofdm_sync_search_shorts(f->ofdm, chunk, 1.0f);
            if (s == 4)
                nfft5 = f->ofdm->acq_nfft;
        }

        unsigned long used = f->ofdm->acq_fold_used;
        size_t bytes = freedv_get_acq_fold_bytes(f);
        printf("%-10s %8d %8d %5d %6d %9lu %10zu\n",
               table[i].name, f->ofdm->samplesperframe, nfft5, 4,
               ret, used, bytes);
        TEST_ASSERT_EQUAL_INT(ret, used > 0 ? 1 : 0);
        freedv_close(f);
    }
}

int main(void)
{
    BE = &modem_backend_freedv;
    UNITY_BEGIN();
    RUN_TEST(test_default_off_and_never_used);
    RUN_TEST(test_switch_reaches_backend_instances);
    RUN_TEST(test_env_value_rules);
    RUN_TEST(test_enabled_runs_fold_on_noise);
    RUN_TEST(test_log_line_counts);
    RUN_TEST(test_lazy_stock_transforms);
    RUN_TEST(test_alloc_failure);
    RUN_TEST(test_cache_invalidation);
    RUN_TEST(test_cache_reuse_without_invalidation);
    RUN_TEST(test_nfft_change);
    RUN_TEST(test_unaligned_grid);
    RUN_TEST(test_search_decline_step);
    RUN_TEST(test_fft_off_clears_fold);
    RUN_TEST(test_postamble_off_zeroes_diagnostics);
    RUN_TEST(test_per_mode_table);
    return UNITY_END();
}
