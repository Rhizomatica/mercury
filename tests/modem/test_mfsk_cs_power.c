/* The carrier-sense continuation test's power ratio (#691): what it reads for noise, for a
 * burst, and the cases where it must give no verdict or a wrong one (the limits, pinned). */
#include "unity.h"
#include <math.h>
#include <stdlib.h>
#include <complex.h>
#include "mfsk_cs_power.h"

#define L 10240          /* CS_CONT_K symbols of MFSK500 (32 x 320): shorter blocks make the quietest of several read well under the mean by chance */
#define N (40 * L)

void setUp(void) { srand(7); }
void tearDown(void) {}

static double gauss(void)
{
    double u = (rand() + 1.0) / (RAND_MAX + 2.0), v = (rand() + 1.0) / (RAND_MAX + 2.0);
    return sqrt(-2.0 * log(u)) * cos(2.0 * M_PI * v);
}

/* noise of amplitude sd (complex, sd per component) over [a, b), plus a tone of amplitude amp */
static void fill(double complex *bf, long a, long b, double sd, double amp)
{
    for (long i = a; i < b; i++)
        bf[i] = sd * (gauss() + I * gauss()) + amp * cexp(I * 0.37 * (double)i);
}

/* Noise reads about 1 against its own floor, a burst well over the threshold. */
void test_noise_reads_near_one_and_a_burst_reads_high(void)
{
    static double complex bf[N];
    fill(bf, 0, N, 1.0, 0.0);
    fill(bf, 30 * L, 36 * L, 1.0, 1.0);          /* a burst 3 dB over the noise (tone power = noise power / 2... per component) */
    double r;
    TEST_ASSERT_TRUE(mfsk_cs_power_ratio(bf, N, 10 * L, L, 6 * L, &r));
    TEST_ASSERT_TRUE_MESSAGE(r > 0.9 && r < 1.1, "noise against the floor before it");
    TEST_ASSERT_TRUE(mfsk_cs_power_ratio(bf, N, 31 * L, L, 6 * L, &r));
    TEST_ASSERT_TRUE_MESSAGE(r > 1.3, "a burst against the floor before it");
}

/* No quiet audio before the host (the window is cleared after every decode): no verdict,
 * so the caller keeps the carrier. */
void test_no_quiet_block_before_the_host_gives_no_verdict(void)
{
    static double complex bf[N];
    fill(bf, 0, N, 1.0, 0.0);
    double r = 0.0;
    TEST_ASSERT_FALSE(mfsk_cs_power_ratio(bf, N, 20 * L, L, 0, &r));        /* nothing before the host */
    TEST_ASSERT_FALSE(mfsk_cs_power_ratio(bf, N, 20 * L, L, L - 1, &r));    /* less than one block */
    TEST_ASSERT_FALSE(mfsk_cs_power_ratio(bf, N, N - L / 2, L, 6 * L, &r)); /* the stretch is not all in view */
    TEST_ASSERT_FALSE(mfsk_cs_power_ratio(bf, N, -1, L, 6 * L, &r));
    for (long i = 0; i < N; i++) bf[i] = 0.0;
    TEST_ASSERT_FALSE_MESSAGE(mfsk_cs_power_ratio(bf, N, 20 * L, L, 6 * L, &r), "digital silence: no floor to divide by");
}

/* Pinned limit: the floor is the one from before the host.  If the noise FELL since (the
 * channel went quieter as the host's QSB or a neighbour ended), a weak burst that is above
 * the new floor but under the old one reads about 1 and is released.  The test then errs
 * towards a missed carrier, which is why the threshold is 1.07 and K = 32, not tighter. */
void test_a_floor_that_fell_hides_a_weak_burst(void)
{
    static double complex bf[N];
    fill(bf, 0, 12 * L, 1.0, 0.0);               /* the floor before the host: sd 1 */
    fill(bf, 12 * L, N, 0.5, 0.0);               /* ... then it falls by 6 dB */
    fill(bf, 30 * L, 36 * L, 0.5, 0.5);          /* a burst 3 dB over the NEW floor */
    double r;
    TEST_ASSERT_TRUE(mfsk_cs_power_ratio(bf, N, 31 * L, L, 6 * L, &r));
    TEST_ASSERT_TRUE_MESSAGE(r < 1.07, "pinned: the burst reads as noise against the old floor");
}

/* Pinned limit, the other way: if the noise ROSE, a phantom reads over the threshold and is
 * held, as without the test.  Nothing real is lost. */
void test_a_floor_that_rose_holds_a_phantom(void)
{
    static double complex bf[N];
    fill(bf, 0, 12 * L, 1.0, 0.0);
    fill(bf, 12 * L, N, 1.5, 0.0);               /* the floor rises by 3.5 dB */
    double r;
    TEST_ASSERT_TRUE(mfsk_cs_power_ratio(bf, N, 31 * L, L, 6 * L, &r));
    TEST_ASSERT_TRUE_MESSAGE(r > 1.07, "pinned: a phantom is held when the noise has risen");
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_noise_reads_near_one_and_a_burst_reads_high);
    RUN_TEST(test_no_quiet_block_before_the_host_gives_no_verdict);
    RUN_TEST(test_a_floor_that_fell_hides_a_weak_burst);
    RUN_TEST(test_a_floor_that_rose_holds_a_phantom);
    return UNITY_END();
}
