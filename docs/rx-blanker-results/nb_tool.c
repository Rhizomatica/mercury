/* Bench tool for docs/RX-BLANKER-FINDINGS.md, not built by any Makefile:
 *   gcc -O2 -Imodem -o nb_tool docs/rx-blanker-results/nb_tool.c modem/rx_blanker.c -lm
 *
 * nb_tool fading OUT SPREAD_HZ SECONDS SEED
 *     writes a fading file for ch (--fading_dir): slow_fading_samples.float
 *     at 0.1 Hz for --mpg, fast_fading_samples.float at 1 Hz for --mpp
 *     (codec2's Octave ch_fading.m, which made them, is not in the tree)
 * nb_tool rms IN
 *     prints the RMS of a raw int16 file (the noise floor, from ch on silence)
 * nb_tool impulses IN OUT NOISE_RMS PEAK_DB RATE CLUSTER_MS PERIODIC SEED
 *     scales IN by 0.05 (headroom) and adds impulse noise:
 *     RATE events per second, Poisson, or every 1/RATE s when PERIODIC is 1
 *     (power-line noise); an event is one impulse, or, with CLUSTER_MS > 0, a
 *     static crash: impulses at ~1 per ms for CLUSTER_MS.  Each impulse's
 *     peak, after a 300-2700 Hz band-pass (the radio's IF filter), is
 *     PEAK_DB over NOISE_RMS * 0.05, give or take 6 dB (uniform in dB),
 *     random sign.
 * nb_tool blank IN OUT on|off
 *     runs rx_blanker_process over the file in 160-sample chunks; the
 *     blanker's RX_BLANKER_DELAY is taken out so OUT lines up with IN. */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "rx_blanker.h"

#define FS 8000
#define NTAP 65

static int16_t *readall(const char *p, long *n)
{
    FILE *f = fopen(p, "rb");
    if (!f) { perror(p); exit(1); }
    fseek(f, 0, SEEK_END); *n = ftell(f) / 2; rewind(f);
    int16_t *b = malloc((size_t)*n * 2 + 2);
    if (fread(b, 2, (size_t)*n, f) != (size_t)*n) { perror(p); exit(1); }
    fclose(f);
    return b;
}
static void writeall(const char *p, const int16_t *b, long n)
{
    FILE *f = fopen(p, "wb");
    fwrite(b, 2, (size_t)n, f);
    fclose(f);
}

static uint64_t rs = 88172645463325252ull;
static double urand(void)
{
    rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17;
    return (double)(rs >> 11) / 9007199254740992.0;
}

static double grand(void)
{
    double u = urand(), v = urand();
    if (u < 1e-300) u = 1e-300;
    return sqrt(-2 * log(u)) * cos(2 * M_PI * v);
}

/* ch's fading file (ch.c): 4 floats, the last the power gain's root; then
 * per 8 kHz sample two complex gains, the direct and the delayed path.  Each
 * path: complex white noise at 100 Hz through a Gaussian filter whose
 * spectrum has sigma = spread / 2 (ITU-R F.1487's "Doppler spread"),
 * linearly interpolated to 8 kHz, scaled to unit power. */
static int make_fading(const char *path, double spread, double secs)
{
    const int R = 100;
    long nl = (long)(secs * R) + 4, ns = (long)(secs * FS);
    double sg_t = 1.0 / (2 * M_PI * (spread / 2));   /* time-domain sigma, s */
    int half = (int)ceil(4 * sg_t * R);
    double *g = malloc(sizeof(double) * (2 * half + 1)), gs = 0;
    for (int k = -half; k <= half; k++) {
        double t = (double)k / R;
        g[k + half] = exp(-t * t / (2 * sg_t * sg_t));
        gs += g[k + half] * g[k + half];
    }
    for (int k = 0; k <= 2 * half; k++) g[k] /= sqrt(gs);
    double *w = malloc(sizeof(double) * 4 * (nl + 2 * half));
    for (long i = 0; i < 4 * (nl + 2 * half); i++) w[i] = grand() / sqrt(2.0);
    double *lr = calloc((size_t)nl * 4, sizeof *lr);
    for (long i = 0; i < nl; i++)
        for (int c = 0; c < 4; c++) {
            double y = 0;
            for (int k = 0; k <= 2 * half; k++) y += g[k] * w[4 * (i + k) + c];
            lr[4 * i + c] = y;
        }
    FILE *f = fopen(path, "wb");
    float hdr[4] = {0, 0, 0, (float)(1 / sqrt(2.0))};
    fwrite(hdr, sizeof(float), 4, f);
    for (long s = 0; s < ns; s++) {
        double pos = (double)s * R / FS;
        long i = (long)pos;
        double fr = pos - i;
        float v[4];
        for (int c = 0; c < 4; c++)
            v[c] = (float)((1 - fr) * lr[4 * i + c] + fr * lr[4 * (i + 1) + c]);
        fwrite(v, sizeof(float), 4, f);
    }
    fclose(f);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 3) { fprintf(stderr, "see the comment at the top\n"); return 2; }
    if (!strcmp(argv[1], "fading")) {
        rs ^= (uint64_t)atoll(argv[5]) * 0x9E3779B97F4A7C15ull;
        return make_fading(argv[2], atof(argv[3]), atof(argv[4]));
    }
    long n;
    int16_t *x = readall(argv[2], &n);

    if (!strcmp(argv[1], "rms")) {
        double e = 0;
        for (long i = 0; i < n; i++) e += (double)x[i] * x[i];
        printf("%.3f\n", sqrt(e / n));
        return 0;
    }

    if (!strcmp(argv[1], "impulses")) {
        double nrms = atof(argv[4]) * 0.05, pk = atof(argv[5]), rate = atof(argv[6]);
        double cl_ms = atof(argv[7]);
        int periodic = atoi(argv[8]);
        rs ^= (uint64_t)atoll(argv[9]) * 0x9E3779B97F4A7C15ull;
        if (!rs) rs = 1;

        /* band-pass 300-2700 Hz: windowed-sinc difference, Hamming */
        double h[NTAP], hmax = 0;
        for (int i = 0; i < NTAP; i++) {
            double t = i - (NTAP - 1) / 2.0;
            double lp2 = (t == 0) ? 2.0 * 2700 / FS : sin(2 * M_PI * 2700 / FS * t) / (M_PI * t);
            double lp1 = (t == 0) ? 2.0 * 300 / FS : sin(2 * M_PI * 300 / FS * t) / (M_PI * t);
            h[i] = (lp2 - lp1) * (0.54 - 0.46 * cos(2 * M_PI * i / (NTAP - 1)));
            if (fabs(h[i]) > hmax) hmax = fabs(h[i]);
        }
        double *imp = calloc((size_t)n + NTAP, sizeof *imp);
        long events = 0;
        double t = periodic ? urand() / rate : -log(1 - urand()) / rate;
        while (t * FS < n) {
            long n_in = 1;
            if (cl_ms > 0) n_in = (long)(cl_ms + 0.5);
            double t0 = t;
            for (long k = 0; k < n_in; k++) {
                long s = (long)(t0 * FS) + (cl_ms > 0 ? (long)(urand() * cl_ms * FS / 1000) : 0);
                if (s >= n) continue;
                double db = pk + (urand() * 12 - 6);
                double a = nrms * pow(10, db / 20) / hmax;   /* filtered peak ~= a * hmax */
                imp[s] += urand() < 0.5 ? -a : a;
            }
            events++;
            t += periodic ? 1.0 / rate : -log(1 - urand()) / rate;
        }
        long clipped = 0;
        for (long i = 0; i < n; i++) {
            double y = 0;
            for (int k = 0; k < NTAP; k++) {
                long j = i - k;
                if (j >= 0) y += h[k] * imp[j];
            }
            y += x[i] * 0.05;
            if (y > 32767) { y = 32767; clipped++; }
            if (y < -32768) { y = -32768; clipped++; }
            x[i] = (int16_t)lrint(y);
        }
        fprintf(stderr, "events %ld clipped %ld\n", events, clipped);
        writeall(argv[3], x, n);
        return 0;
    }

    if (!strcmp(argv[1], "blank")) {
        rx_blanker_t *b = rx_blanker_new(!strcmp(argv[4], "on"));
        const int D = RX_BLANKER_DELAY;
        int16_t *y = calloc((size_t)n + D, sizeof *y);
        memcpy(y, x, (size_t)n * 2);
        for (long i = 0; i < n + D; i += 160) {
            int k = (n + D - i < 160) ? (int)(n + D - i) : 160;
            rx_blanker_process(b, y + i, k);
        }
        if (b) {
            fprintf(stderr, "blanked %.2f%% impulses %lu level_blocks %lu\n",
                    100.0 * b->blanked / (double)n, (unsigned long)b->impulses,
                    (unsigned long)b->level_blocks);
            writeall(argv[3], y + D, n);
        } else {
            writeall(argv[3], y, n);
        }
        rx_blanker_free(b);
        return 0;
    }
    return 2;
}
