/* MFSK modem backend — see modem_mfsk.h.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "modem_mfsk.h"
#include "mfsk.h"
#include "mfsk_ofdm.h"
#include "mfsk_sync.h"
#include "mfsk_ldpc.h"

/* How much may be Chase-combined before the accumulator is abandoned.  Sized
 * from the MFSK CALL retry cadence (~18 s apart, at most a handful of tries):
 * long enough to hold one genuine retry sequence together, short enough that an
 * abandoned sequence cannot reach the next caller. */
#define MFSK_HARQ_MAX_COPIES 4
#define MFSK_HARQ_WINDOW_MS  90000ULL
#include "freedv_api.h"   /* freedv_gen_crc16 — codec-independent CRC16 */

#include <complex.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <string.h>
#include <pthread.h>
#include <stdatomic.h>

/* Passband geometry — matches the validated offline harness (docs/MFSK-PORT.md). */
#define MFSK_FS       8000.0
#define MFSK_NFFT     256          /* the floor's; the 500 Hz modes vary it */
#define MFSK_NFFT_MAX 512
/* Carrier.  The 32 tones are the middle 32 of the 50 DC-centred subcarriers,
 * bins -16..+15 at baseband.  mfsk_synth takes the real part against the
 * conjugate carrier, which mirrors the spectrum: on the air they are bins
 * -15..+16 around the carrier, centred half a bin (15.625 Hz) ABOVE it.  Half
 * a bin below 1500 Hz therefore puts them on 1500 Hz, where every codec2 mode
 * is centred: 1015.6..1984.4 Hz.  Through 1.9.18 the carrier was 2000 Hz,
 * carried over from the offline harness, which put the tones on 1531..2500 Hz
 * -- off-centre in the radio's passband, and away from every other mode.
 *
 * MFSK_FC / MFSK_FS = 95/512, so the carrier phasor repeats every
 * MFSK_FC_PERIOD samples and is read from a table (fc_phasor): no
 * trigonometry per sample, which on a Pi 4 is a sizeable share of what a
 * listening station spends.  The period must stay a power of two holding a
 * whole number of carrier cycles, or the phase jumps every period.  A small
 * jump the non-coherent detector rides through (a 1 Hz error on the 2 kHz
 * geometry, ~46 degrees every 128 ms, still decoded), a large one costs it
 * the burst; test_mfsk_modem's round trips cover every geometry. */
#define MFSK_FC        (1500.0 - 0.5 * MFSK_FS / MFSK_NFFT)   /* 1484.375 Hz */
/* 1024 holds a whole number of cycles of all three carriers: 1484.375 Hz
 * (190 cycles), for the 15.625 Hz-spaced mode 1492.1875 Hz (191), and for
 * the 62.5 Hz-spaced one (MERCURY_MODE_MFSK_W2) 1468.75 Hz (188). */
#define MFSK_FC_PERIOD 1024
#define MFSK_NCAR     50
#define MFSK_CS_SLOTS 8                 /* carriers held at once by carrier sense */
#define MFSK_GI       0.25
#define MFSK_M        32
/* Passband amplitude.
 *
 * 32-carrier OFDM has a high peak-to-average ratio, and this scale is applied
 * to the IFFT output directly: at 6000 the true peak came to 42426 against a
 * 32767 rail, so mfsk_emit() hard-clipped 45% of its own payload samples before
 * the signal ever reached the radio.  PAPR measured 1.9 dB -- the burst was
 * closer to a square wave than to OFDM.  Sync survived that (correlation is
 * robust to clipping, the preamble still peaked at 0.889) but the subcarriers
 * lost orthogonality and the LDPC payload never passed CRC on the air, while
 * the offline round-trip still "passed" because both ends saw the same
 * deterministic distortion.
 *
 * 2200 puts the true peak at ~15.5k, about -6.5 dBFS, which leaves room for the
 * operator's TX gain (up to +6 dB) before the rail.  Do not raise this without
 * re-measuring the peak: the clamp below hides the damage instead of reporting
 * it. */
#define MFSK_TXAMP    2200.0
/* Symbol-boundary crossfade, in samples (see mfsk_synth).  Must not exceed
 * the guard interval (MFSK_GI * MFSK_NFFT = 64), which the receiver drops. */
#define MFSK_XFADE    32
/* SNR3k from per-bin energies: one bin is MFSK_FS/MFSK_NFFT = 31.25 Hz wide,
 * the reference band 3 kHz, so 10*log10(31.25/3000) = -19.82 dB.  The
 * correction is fitted against codec2's ch: test-TX frames at SNR3k +9.0,
 * +4.0, -1.0, -5.2, -8.0, -10.0, -11.0, -12.0 dB read 1.1..1.4 dB high,
 * linear over the range, frame-to-frame spread ~0.1 dB. */
#define MFSK_SNR_BIN_TO_3K_DB  (-19.82)
/* The median of exponentially distributed bin energies over their mean. */
#define MFSK_SNR_MEDIAN        0.693147180559945
/* -1.3 with the noise outside the band; the in-band median reads the floor
 * 0.2-0.4 dB lower from -6 to +5 dB (test_mfsk_modem, white noise), so 0.25
 * more keeps the floor's readings where they were -- on air they agreed with
 * DATAC16's (+0.5 to +2.8 dB, K7EK, KG9NI, VE4KLM). */
#define MFSK_FADE_SEGS         8   /* the eighths a frame's fade is read over */
#ifndef MFSK_SNR_CAL_DB
#define MFSK_SNR_CAL_DB        (-1.05)
#endif
/* Frequency hypotheses in HALF subcarriers (15.625 Hz), spanning +/-3 bins,
 * i.e. about +/-94 Hz of dial error -- well past what a pair of HF radios
 * drift apart by.
 *
 * Half-bin steps, not whole: a whole-bin grid leaves the worst case sitting
 * exactly between two hypotheses, where the tone energy splits across two FFT
 * bins and neither template captures it. Measured with a whole-bin grid --
 * 31/62/94 Hz recovered to 10/10, but 16/47/110 Hz stayed at 0/10. Half-bin
 * steps bound the residual at a quarter bin (7.8 Hz), which decodes cleanly.
 *
 * Ordered nearest-first at search time and latched once found, so a correctly
 * tuned link pays for exactly one correlation, as before. */
#define MFSK_FREQ_HYPS   13
#define MFSK_FREQ_HYP_LO (-6)          /* in half-bins */
/* At half the spacing the same +/-94 Hz takes twice the hypotheses. */
#define MFSK_FREQ_HYPS_MAX 25

#define MFSK_LPF_TAPS 63
/* The 500 Hz modes' payload decoder filters to their tones (see mfsk_be_open). */
#define MFSK_LPF_NARROW_FC   400.0
#define MFSK_LPF_NARROW_TAPS 191
#define MFSK_LPF_TAPS_MAX    MFSK_LPF_NARROW_TAPS
#define MFSK_LPF_FC   1000.0

/* Sample-clock error the payload decoder searches, as receiver samples per
 * transmitted sample: 1 +/- MFSK_RATE_MAX in MFSK_RATE_STEP steps.
 *
 * The burst is read symbol by symbol at the nominal spacing, so a clock
 * error walks the FFT window off its symbols: past about +/-0.2 % the last
 * symbols of a 13 s burst sit a whole guard interval out and no frame
 * decodes.  A sound card is normally within 100 ppm, but an audio chain that
 * converts rates need not be: on the bench, a capture through ALSA's plug
 * converter at 8 kHz ran 1.5 % slow, and no MFSK frame decoded from it until
 * it was resampled, while the OFDM modes, which track timing, carried on.
 * (Mercury's own paths on the bench measured no error.)  Acquisition still finds the burst -- each preamble
 * symbol is correlated on its own, and the shift of 1500 Hz the clock causes
 * (23 Hz at 1.5 %) is just another dial offset to the frequency search -- so
 * only the payload needs the ratio, and it has hundreds of symbols to measure
 * it with.  (At 1.5 % the floor still needs about 1 dB more than on a good
 * clock, most of it the frequency grid's: 23 Hz is midway between two
 * hypotheses, and a dial 23 Hz off costs the same.)
 * The step is under the +/-0.2 % a payload tolerates, and a finer pass
 * halves it. */
#define MFSK_RATE_MAX  0.02
#define MFSK_RATE_STEP 0.0025

/* A gap in the transmitted audio.  When the transmitting station's playback
 * runs dry (radiod logs "radio playback: underrun ... played as silence"),
 * silence goes into the burst and everything after it arrives late: on air
 * 25 ms of it, about 4.5 s into a 13 s floor frame, and the frame was lost at
 * 18 dB SNR -- both stations' radiod did this every minute or two.  The
 * preamble then places the symbols before the gap and the postamble those
 * after it, and neither all of them, so a payload whose two anchors disagree
 * by MFSK_SLIP_MIN samples up to MFSK_SLIP_MAX_SYMB symbols is also read with
 * a switch from the one to the other, at the symbol that makes the tones
 * strongest (mfsk_try_split).  Below MFSK_SLIP_MIN the guard interval
 * absorbs it. */
#define MFSK_SLIP_MIN      8
#define MFSK_SLIP_MAX_SYMB 2

typedef struct {
    int mode;
    int nfft;                       /* MFSK_NFFT, 512 for 15.625 Hz tones, 128 for 62.5 Hz */
    int fcg;                        /* carrier table: 0 = MFSK_FC, 1 = the 512-point one, 2 = the 128-point one */
    int nhyp, hyp_lo;               /* frequency hypotheses, in half-bins */
    double snr_bin_to_3k_db;        /* one bin's width against 3 kHz */
    mfsk_t m;
    ofdm_frame_t o;
    /* The receiver runs at MFSK_FS / dec after its filter (mfsk_downmix):
     * orx, nfft_r and Nr are o, nfft and Nofdm at that rate, and every
     * position in bf -- anchors, payload starts, b_abs -- counts its samples.
     * dec is 1 but for the 500 Hz geometry. */
    int dec;
    ofdm_frame_t orx;
    int nfft_r, Nr;
    const mfsk_ldpc_code_t *code;   /* rate 8/16 */
    mfsk_ldpc_ws_t *ldpc;           /* this decoder's own LDPC workspace */
    int Nofdm, P, bps, NPAY;
    size_t frame_bytes;             /* K/8 (payload + CRC16) */

    double lpf[MFSK_LPF_TAPS_MAX];
    int    lpf_taps;
    long tx_n;                      /* TX carrier phase counter (per burst) */
    double complex tx_tail[MFSK_XFADE]; /* last symbol's faded-out suffix */
    int      tx_have_tail;          /* ...to add to the next symbol's head */

    /* RX sliding window (int16 passband) */
    int16_t *rxbuf;
    int      rxlen, rxcap;
    int      rxhold;                /* what the window keeps when it slides */
    long     since_search;          /* samples appended since last detect attempt */

    /* RX scratch (preallocated) */
    double complex *bf;             /* downmixed+filtered baseband, rxcap long */
    double complex *bb;             /* downmixed, pre-LPF, rxcap long (persistent:
                                     * the downmix+FIR is incremental, see
                                     * mfsk_downmix) */
    int      bb_len;                /* samples of bb that are downmixed        */
    int      bf_len;                /* samples of bf that are FINAL (filtered) */
    /* The same filtered baseband at the full rate, for the payload reads:
     * bf itself when dec is 1; otherwise filled only once a burst's preamble
     * is in view (mfsk_full_rate), so an idle listener never pays for it.
     * Payload positions, keys and pre_fail_abs count its samples (n_abs). */
    double complex *bf8;
    int      bf8_len;
    int      bf8_lo;                /* bf8 below this was never computed       */
    long     n_abs;                 /* absolute index of rxbuf[0] — keeps the
                                     * carrier phase tied to the sample, not to
                                     * its position in a sliding buffer        */
    long     b_abs;                 /* ...and of bf[0]: n_abs / dec            */
    mfsk_cplx      *rb;             /* NPAY*NCAR depadded bins */
    int             nb;             /* NPAY*bps transmitted bit slots (>= N) */
    int            *ilv;            /* interleaver: coded index per tx slot   */
    float          *llr;            /* nb LLRs, in transmitted order          */
    float          *llr_di;         /* N LLRs, deinterleaved into code order  */
    float          *llr_acc;        /* HARQ: summed LLRs across received copies */
    int             harq_on;        /* accumulate across bursts when non-zero   */
    int             harq_copies;    /* copies currently summed into llr_acc     */
    uint64_t        harq_first_ms;  /* when the current accumulation started    */
    int            *info;           /* K info bits */
    double complex *preT, *pstT;
    int             pst_span;      /* postamble rescue radius, in half-bins */
    long            pst_shift_abs; /* last shifted tail tried plus one symbol */
    long            pst_shift_scan_abs; /* end of shifted search, before overlap */
    /* Preamble templates pre-rotated by each frequency hypothesis. A dial
     * error shifts every tone; beyond half a subcarrier (15.6 Hz here) the
     * nominal FFT bins see nothing and the mode goes stone deaf. Measured on
     * the unmodified decoder: 12 Hz decoded 10/10, 16 Hz decoded 0/10. */
    double complex *preT_hyp[MFSK_FREQ_HYPS_MAX];
    int             freq_hb;        /* latched hypothesis, in HALF subcarriers */
    int             freq_locked;    /* a decode confirmed freq_hb            */
    /* Receiver samples per transmitted sample (see MFSK_RATE_MAX): the last
     * frame's, which the next burst is read at first, 1.0 until one is. */
    double          rate;
    /* The decode last attempted (mfsk_decode_at): its anchor (an absolute
     * index, -1 for none), sample ratio and dial offset in half subcarriers.
     * Its LLRs are in llr_di and its SNR sums in dm_snr_s/_n. */
    long            dm_key;
    double          dm_rate, dm_hb, dm_snr_s, dm_snr_n, dm_fade;
    long            pst_tried_abs;  /* furthest postamble whose payload was tried */
    long            pre_fail_abs;   /* where the payload of the last preamble whose
                                     * read failed starts (nominal rate), or -1:
                                     * the other anchor of a burst with a gap */
    /* The last frame's offset on air, Hz (positive: above nominal), for
     * get_freq_offset. */
    float           foff_hz;
    int             foff_valid;
    double          preE[MFSK_MAX_PREAMBLE_SYMB], pstE[MFSK_MAX_PREAMBLE_SYMB];
    int             preN, pstN;

    long  tried_abs;       /* anchor whose payload we have already decoded once */
    long  reject_abs;      /* furthest anchor whose resident payload failed CRC;
                            * the next search restarts past it so one false peak
                            * cannot mask the real burst behind it */
    long  anchor_abs;      /* absolute sample index of a located preamble, or
                            * -1: lets a burst be tracked without re-correlating
                            * the whole window on every attempt */
    long  carrier_abs;     /* a preamble whose payload is still arriving, or -1 */
    long  carrier2_abs[MFSK_CS_SLOTS];  /* others, begun inside a burst that is held (#691), or -1 */
    bool  carrier_judged;  /* the cached carrier was re-correlated once with its whole window in view: the verdict holds */
    bool  carrier2_judged[MFSK_CS_SLOTS];
    bool  carrier2_cont[MFSK_CS_SLOTS];   /* the continuation test (mfsk_cs_continues) passed: a burst, not a phantom */
    long  cs_gone_start;   /* where a carrier that has expired began, or -1: the main carrier's start when it expires, the earliest
                            * start among the slots' -- the host of one begun inside it.  With one burst inside another the
                            * later one's end is forgotten, which only errs toward holding */
    long  cs_hit_abs[16];  /* the last carrier hits, in input samples, for the tests (a ring: cs_nhits counts them all) */
    int   cs_nhits;
    long  pre_scan_abs;    /* preamble offsets below this were searched: none, or -1 */
    long  pst_scan_abs;    /* postamble offsets below this were searched: none, or -1 */
    long  carrier_scan_abs;/* carrier sense has searched up to here, or -1 */
    int   last_sync;
    float last_snr;
    float last_fade;                /* the last frame's in-frame SNR spread (dB) */

    /* Carousel session seed, as freedv_set_crc_seed: every frame's CRC16 is
     * XORed with it, so an earlier or foreign session's frames fail. */
    uint16_t crc_seed;
    int      crc_accept_plain;  /* also accept an unseeded CRC */
    int      rx_seeded;         /* the last frame matched the seed */
} mfsk_modem_t;

/* Forget every carrier carrier sense holds, and where it had looked to. */
static void mfsk_cs_forget(mfsk_modem_t *h)
{
    h->carrier_abs = h->carrier_scan_abs = -1;
    h->carrier_judged = false;
    for (int i = 0; i < MFSK_CS_SLOTS; i++) { h->carrier2_abs[i] = -1; h->carrier2_judged[i] = false; h->carrier2_cont[i] = false; }
    h->cs_gone_start = -1;
}

/* Windowed-sinc low-pass (matches the harness). */
static void mklpf_n(double *lpf, double fc, int taps)
{
    double s = 0.0;
    for (int i = 0; i < taps; i++)
    {
        int k = i - taps / 2;
        double h = (k == 0) ? 2.0 * M_PI * fc / MFSK_FS
                            : sin(2.0 * M_PI * fc / MFSK_FS * k) / (M_PI * k);
        h *= 0.54 - 0.46 * cos(2.0 * M_PI * i / (taps - 1));
        lpf[i] = h; s += h;
    }
    for (int i = 0; i < taps; i++) lpf[i] /= s;
}

static void mklpf(double *lpf, double fc) { mklpf_n(lpf, fc, MFSK_LPF_TAPS); }

/* The carrier phasor e^(j*2*pi*fc*n/MFSK_FS), one period of it, for the
 * 256-point geometry (g 0), the 512-point one (g 1) and the 128-point one
 * (g 2).  Every way the tones are centred on 1500 Hz: fc sits half a bin
 * below it. */
static double complex g_fc_ph[3][MFSK_FC_PERIOD];
/* The FFT size of carrier table g: 256, 512 and (g 2) 128. */
static int fcg_nfft(int g) { return g == 2 ? MFSK_NFFT / 2 : MFSK_NFFT << g; }
static pthread_once_t g_fc_once = PTHREAD_ONCE_INIT;

static void fc_table_init(void)
{
    for (int g = 0; g < 3; g++)
    {
        double fc = 1500.0 - 0.5 * MFSK_FS / (double)fcg_nfft(g);   /* 1468.75 Hz at g 2: 188 cycles a period */
        for (int n = 0; n < MFSK_FC_PERIOD; n++)
        {
            double ph = 2.0 * M_PI * fc / MFSK_FS * (double)n;
            g_fc_ph[g][n] = cos(ph) + I * sin(ph);
        }
    }
}

/* n is an absolute sample index (never negative). */
static inline double complex fc_phasor_g(int g, long n)
{
    return g_fc_ph[g][n & (MFSK_FC_PERIOD - 1)];
}
static inline double complex fc_phasor(long n) { return fc_phasor_g(0, n); }

/* ---- lifecycle -------------------------------------------------------- */

static void mfsk_be_close(void *ctx);

static void *mfsk_be_open(int mode)
{
    mfsk_modem_t *h = (mfsk_modem_t *)calloc(1, sizeof(*h));
    if (!h) return NULL;

    h->mode = mode;
    int geom = mercury_mode_mfsk_geom(mode);   /* a short connect frame's: its floor's */
    int M = MFSK_M;
    h->nfft = MFSK_NFFT;
    if (geom == MERCURY_MODE_MFSK_N16) M = 16;
    if (geom == MERCURY_MODE_MFSK_N32) h->nfft = 2 * MFSK_NFFT;
    if (geom == MERCURY_MODE_MFSK_W2) h->nfft = MFSK_NFFT / 2;
    h->fcg = h->nfft == MFSK_NFFT ? 0 : h->nfft > MFSK_NFFT ? 1 : 2;
    /* +/-94 Hz in half-bins of this geometry: 7 hypotheses at 62.5 Hz. */
    h->hyp_lo = MFSK_FREQ_HYP_LO * h->nfft / MFSK_NFFT;
    h->nhyp = 1 - 2 * h->hyp_lo;
    h->snr_bin_to_3k_db = MFSK_SNR_BIN_TO_3K_DB - 10.0 * log10((double)h->nfft / MFSK_NFFT);
    mfsk_init(&h->m, M, MFSK_NCAR, 1);
    ofdm_frame_init(&h->o, h->nfft, MFSK_NCAR, MFSK_GI, 0);
    /* Code rate.  All five ported codes share N=1600, so the burst is the
     * same whatever the rate (13.5 s at the floor's geometry, 26.2 s at the
     * 500 Hz one, 6.56 s at the 2 kHz one) -- a lower rate costs payload, not
     * airtime.  Measured
     * anyway: with acquisition fixed, rate 1/8 buys only ~0.5 dB over rate 1/2
     * (4/20 vs 0/20 at SNR3k -12.1 dB) because the limit there is the preamble
     * detector reaching its own noise floor, not the code.  Not worth 4x the
     * airtime per byte, so the fringe rung stays at rate 1/2. */
    h->code  = &mfsk_ldpc_8_16;          /* rate 1/2: 100-byte frame */
    /* ...except the short connect frames' rate-1/5 640-bit one: 16 bytes */
    if (mercury_mode_is_mfsk_sc(mode)) h->code = &mfsk_ldpc_4_20;
    h->Nofdm = ofdm_frame_nofdm(&h->o);
    /* The 500 Hz geometry's receiver at 2 kHz.  Its tones span 500 Hz and its
     * filter passes 400 Hz either side of the carrier (below), so a quarter
     * of the rate holds all of it, and a 128-point FFT there has the 512-point
     * one's 15.625 Hz bins: the same symbols, the same templates, at a
     * quarter of the cost.  At 8 kHz its idle listener took 3.3 times the
     * floor's CPU, nearly all of it the preamble search (25 hypotheses of
     * 512-sample symbols against 13 of 256). */
    h->dec = geom == MERCURY_MODE_MFSK_N32 ? 4 : 1;
    if (h->dec == 1)
        h->orx = h->o;
    else
        ofdm_frame_init(&h->orx, h->nfft / h->dec, MFSK_NCAR, MFSK_GI, 0);
    h->nfft_r = h->orx.Nfft;
    h->Nr     = ofdm_frame_nofdm(&h->orx);
    h->P     = h->m.preamble_nSymb;
    h->bps   = mfsk_bits_per_symbol(&h->m);
    h->NPAY  = (h->code->N + h->bps - 1) / h->bps;
    h->frame_bytes = (size_t)h->code->K / 8;
    pthread_once(&g_fc_once, fc_table_init);
    /* The 500 Hz modes filter to their tones.  The sync statistic divides
     * by the energy the filter passes (mfsk_sync_search), so noise outside the
     * tones costs acquisition: at 15.625 Hz spacing, where the code needs 3 dB
     * less than the floor's, acquisition was the limit, and passing 2 kHz of
     * noise for 500 Hz of tones cost 2.5 dB (AWGN 50 % at -12.3 dB SNR3k, -14.6
     * filtered to 360 Hz).  400 Hz keeps the outer tones of a burst at the
     * edge of the +/-94 Hz dial search, and 191 taps keep the band edge sharp:
     * it measured as well as 360 Hz over 127 taps on frequency, and better
     * (37/40 against 31/40 at 500 Hz and 0/40 unfiltered, -13 dB) 90 Hz off.
     * A narrower band raises what noise alone scores; 360 Hz still gave 0
     * false syncs in 1296 s of noise. */
    h->lpf_taps = MFSK_LPF_TAPS;
    if (h->m.M * MFSK_FS / h->nfft <= 500.0)
    {
        h->lpf_taps = MFSK_LPF_NARROW_TAPS;
        mklpf_n(h->lpf, MFSK_LPF_NARROW_FC, h->lpf_taps);
    }
    else if (h->m.M * MFSK_FS / h->nfft > 1000.0)
        /* The 2 kHz geometry: tones to +/-1000 Hz, plus the +/-94 Hz dial
         * search, and a margin.  63 taps suffice here: a 63-tap sinc at 8 kHz
         * has a transition band of ~500 Hz, which lands it in the stopband
         * well before 4 kHz, and the sync statistic divides by the energy
         * the filter passes, so the wider pass costs acquisition only what
         * the wider tones already cost (MFSK_LPF_NARROW_* explains the
         * opposite case, where 500 Hz of tones met 2 kHz of noise). */
        mklpf(h->lpf, 1250.0);
    else
        mklpf(h->lpf, MFSK_LPF_FC);

    /* RX window: one full burst (pre + data + post) plus a few symbols slack. */
    /* Two bursts of window, not one.
     *
     * A payload can only be demodulated while its whole burst is resident, i.e.
     * off + (P+NPAY)*Nofdm <= bf_len.  With a one-burst window that is true only
     * for the ~0.48 s between the data ending and the preamble sliding out the
     * front -- a razor-thin catch that the search, running every 4 symbols, kept
     * missing: measured, `off` never even reached 8000.  Sizing for two bursts
     * makes the burst decodable for a whole burst-length of slide instead, which
     * is the difference between "usually" and "reliably". */
    /* The window keeps two bursts and a margin (rxhold).  It slides by
     * memmove, three buffers of it -- at 2 x 3.6 MB of complex doubles, 25
     * times a second, ~190 MB/s, a quarter of a Pi 4 core spent copying while
     * idle.  So it is allocated a burst larger, and slides only when that
     * slack is used up: about once per burst instead of once per chunk.  The
     * searches resume where they stopped, so the longer window costs them
     * nothing. */
    h->rxhold = (2 * (h->P + h->NPAY) + h->P + 8) * h->Nofdm;
    h->rxcap  = h->rxhold + (h->P + h->NPAY) * h->Nofdm;
    h->rxbuf = (int16_t *)malloc((size_t)h->rxcap * sizeof(int16_t));
    h->bf    = (double complex *)malloc((size_t)h->rxcap * sizeof(double complex));
    h->bf8   = h->dec == 1 ? h->bf : (double complex *)malloc((size_t)h->rxcap * sizeof(double complex));
    h->bf8_len = h->bf8_lo = 0;
    h->bb    = (double complex *)malloc((size_t)h->rxcap * sizeof(double complex));
    h->bb_len = h->bf_len = 0;
    h->n_abs  = 0;
    h->b_abs  = 0;
    h->anchor_abs = -1;
    h->tried_abs  = -1;
    h->reject_abs = -1;
    mfsk_cs_forget(h);
    h->pre_scan_abs = h->pst_scan_abs = -1;
    h->rb    = (mfsk_cplx *)calloc((size_t)h->NPAY * MFSK_NCAR, sizeof(mfsk_cplx));
    /* NPAY*bps, not N: mfsk_demod emits one LLR per transmitted bit slot, and
     * bps need not divide N (M=8 gives 1602 slots for a 1600-bit codeword). */
    h->nb    = h->NPAY * h->bps;
    h->ilv   = (int *)malloc((size_t)h->nb * sizeof(int));
    h->llr   = (float *)malloc((size_t)h->nb * sizeof(float));
    h->llr_di= (float *)malloc((size_t)h->code->N * sizeof(float));
    h->llr_acc = (float *)calloc((size_t)h->code->N, sizeof(float));
    h->harq_on = 0;
    h->harq_copies = 0;
    h->harq_first_ms = 0;
    h->info  = (int *)malloc((size_t)h->code->K * sizeof(int));
    h->ldpc  = mfsk_ldpc_ws_new();
    h->preT  = (double complex *)malloc((size_t)h->P * h->Nofdm * sizeof(double complex));
    /* Slot zero stays nominal. Reserve +/-31.25 Hz at the floor's
     * geometries only; the narrower grid needs twice as many slots. */
    if (h->m.M == 32 && h->nfft >= MFSK_NFFT)
        h->pst_span = 2 * h->nfft / MFSK_NFFT;
    h->pstT = malloc((1 + 2 * h->pst_span) * (size_t)h->m.postamble_nSymb *
                     h->Nr * sizeof(*h->pstT));
    if (!h->rxbuf || !h->bf || !h->bf8 || !h->rb || !h->llr || !h->llr_di || !h->llr_acc || !h->ilv ||
        !h->info || !h->ldpc || !h->preT || !h->pstT)
    {
        if (h->bf8 != h->bf) free(h->bf8);
        free(h->rxbuf); free(h->bf); free(h->rb); free(h->llr); free(h->llr_di); free(h->llr_acc);
        free(h->ilv); free(h->info); mfsk_ldpc_ws_free(h->ldpc); free(h->preT); free(h->pstT); free(h);
        return NULL;
    }
    mfsk_interleave_init(h->ilv, h->nb);
    h->preN = mfsk_sync_build_template(&h->m, &h->orx, h->preT, h->preE);
    /* One template per hypothesis: rotating the TEMPLATE by +k bins matches a
     * received signal shifted by +k bins, and costs nothing at run time beyond
     * the extra correlations. Rotation is continuous across the whole template
     * because the received burst is. */
    for (int hy = 0; hy < h->nhyp; hy++)
    {
        int hb = h->hyp_lo + hy;          /* half-bins */
        h->preT_hyp[hy] = (double complex *)malloc((size_t)h->preN * h->Nr *
                                                   sizeof(double complex));
        if (!h->preT_hyp[hy]) { mfsk_be_close(h); return NULL; }
        for (int n = 0; n < h->preN * h->Nr; n++)
        {
            double ph = M_PI * (double)hb * (double)n / (double)h->nfft_r;
            h->preT_hyp[hy][n] = h->preT[n] * (cos(ph) + I * sin(ph));
        }
    }
    h->freq_hb = 0;
    h->freq_locked = 0;
    h->rate = 1.0;
    h->dm_key = -1;
    h->pst_tried_abs = -1;
    h->pre_fail_abs = -1;
    h->pstN = mfsk_sync_build_postamble_template(&h->m, &h->orx, h->pstT, h->pstE);
    h->pst_shift_abs = h->pst_shift_scan_abs = -1;
    int stride = h->pstN * h->Nr;
    for (int k = 1; k <= h->pst_span; k++)
        for (int n = 0; n < stride; n++)
        {
            double ph = M_PI * k * n / h->nfft_r;
            double complex z = cos(ph) + I * sin(ph);
            h->pstT[(2 * k - 1) * stride + n] = h->pstT[n] * conj(z);
            h->pstT[(2 * k) * stride + n] = h->pstT[n] * z;
        }
    return h;
}

static void mfsk_be_close(void *ctx)
{
    mfsk_modem_t *h = (mfsk_modem_t *)ctx;
    if (!h) return;
    /* bb was never freed here: it is rxcap complex doubles (~3.4 MB), leaked on
     * every open/close cycle. */
    for (int hy = 0; hy < h->nhyp; hy++) free(h->preT_hyp[hy]);
    if (h->bf8 != h->bf) free(h->bf8);
    free(h->rxbuf); free(h->bf); free(h->bb); free(h->rb);
    free(h->llr); free(h->llr_di); free(h->llr_acc); free(h->ilv);
    free(h->info); mfsk_ldpc_ws_free(h->ldpc); free(h->preT); free(h->pstT); free(h);
}

static void mfsk_be_configure(void *ctx, int frames_per_burst, int verbosity)
{
    (void)ctx; (void)frames_per_burst; (void)verbosity; /* MFSK is always 1 frame/burst */
}

/* ---- geometry --------------------------------------------------------- */

static int mfsk_be_bits_per_frame(void *ctx) { return ((mfsk_modem_t *)ctx)->code->K; }
static int mfsk_be_n_tx_samples(void *ctx)
{
    mfsk_modem_t *h = ctx; return h->NPAY * h->Nofdm;
}
static int mfsk_be_n_max_rx_samples(void *ctx)
{
    /* framework demod buffer; MFSK owns the real accumulation window */
    return 2 * ((mfsk_modem_t *)ctx)->Nofdm;
}
static int mfsk_be_n_nom_samples(void *ctx) { return mfsk_be_n_tx_samples(ctx); }
static int mfsk_be_sample_rate(void *ctx)   { (void)ctx; return (int)MFSK_FS; }
/* Occupied bandwidth: the modulator lights nStreams*M contiguous OFDM bins
 * (mfsk_init), spaced MFSK_FS/MFSK_NFFT = 31.25 Hz apart.  Same convention the
 * freedv backend reports (lit carriers x subcarrier spacing), so the two
 * numbers the UI shows for the two backends mean the same thing. */
static int mfsk_be_bandwidth_hz(void *ctx)
{
    const mfsk_t *m = &((mfsk_modem_t *)ctx)->m;
    double spacing = MFSK_FS / (double)((mfsk_modem_t *)ctx)->nfft;
    return (int)((double)(m->nStreams * m->M) * spacing + 0.5);
}

static int mfsk_be_get_mode(void *ctx)       { return ((mfsk_modem_t *)ctx)->mode; }
static int mfsk_be_frames_per_burst(void *ctx) { (void)ctx; return 1; }

/* ---- TX --------------------------------------------------------------- */

/* Emit nsym freq-domain MFSK symbols as int16 passband, advancing the burst
 * carrier phase (h->tx_n) so preamble→data→postamble is phase-continuous. */
static uint64_t mfsk_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

/* Synthesize nsym freq-domain symbols as int16 passband.
 *
 * Each symbol is one IFFT (a tone per lit bin) behind its cyclic prefix.  Laid
 * end to end, every symbol boundary is a jump in phase and frequency -- a
 * click -- and a rectangular tone's spectrum falls off only as 1/f: measured
 * on this output, -27..-34 dB out of band against -50..-66 dB for codec2's
 * modes, and heard on air as spikes across the spectrum.  So the boundaries
 * are crossfaded (windowed overlap-add): a symbol continues cyclically for
 * MFSK_XFADE samples past its end, fading out under a raised cosine, while the
 * next fades in over the same samples.  Both sit inside the next symbol's
 * guard interval, which the receiver discards, so its FFT window sees the
 * symbol exactly as before.  A burst fades in at its start and, when last is
 * set, out over the end of its final symbol.
 *
 * *tx_n is the carrier phase counter (absolute sample index in the burst);
 * tail/have_tail carry the pending fade-out across calls, so preamble, data
 * and postamble join as smoothly as symbols do. */
static int mfsk_synth(const ofdm_frame_t *o, int g, int nofdm, const mfsk_cplx *syms, int nsym,
                      int16_t *out, long *tx_n, double complex *tail, int *have_tail, int last)
{
    static double rise[MFSK_XFADE];
    static int rise_init;
    if (!rise_init) {
        for (int j = 0; j < MFSK_XFADE; j++)
            rise[j] = 0.5 * (1.0 - cos(M_PI * (j + 0.5) / MFSK_XFADE));
        rise_init = 1;
    }
    int written = 0;
    for (int s = 0; s < nsym; s++)
    {
        double complex bins[MFSK_NCAR], pad[MFSK_NFFT_MAX], t[MFSK_NFFT_MAX], cp[MFSK_NFFT_MAX * 2];
        for (int k = 0; k < MFSK_NCAR; k++)
            bins[k] = syms[s * MFSK_NCAR + k].re + syms[s * MFSK_NCAR + k].im * I;
        ofdm_zero_padder(o, bins, pad);
        ofdm_ifft(o, pad, t);
        ofdm_gi_adder(o, t, cp);
        for (int j = 0; j < MFSK_XFADE; j++)
            cp[j] = cp[j] * rise[j] + (*have_tail ? tail[j] : 0);
        if (last && s == nsym - 1)
            for (int j = 0; j < MFSK_XFADE; j++)
                cp[nofdm - MFSK_XFADE + j] *= rise[MFSK_XFADE - 1 - j];
        /* The cyclic continuation past the symbol's end is its body's start. */
        for (int j = 0; j < MFSK_XFADE; j++)
            tail[j] = t[j] * rise[MFSK_XFADE - 1 - j];
        *have_tail = !(last && s == nsym - 1);
        for (int n = 0; n < nofdm; n++)
        {
            double complex p = fc_phasor_g(g, (*tx_n)++);
            double v = MFSK_TXAMP * (creal(cp[n]) * creal(p) + cimag(cp[n]) * cimag(p));
            if (v > 32767.0) v = 32767.0; else if (v < -32768.0) v = -32768.0;
            out[written++] = (int16_t)lrint(v);
        }
    }
    return written;
}

static int mfsk_emit(mfsk_modem_t *h, const mfsk_cplx *syms, int nsym, int16_t *out, int last)
{
    return mfsk_synth(&h->o, h->fcg, h->Nofdm, syms, nsym, out, &h->tx_n,
                      h->tx_tail, &h->tx_have_tail, last);
}

static int mfsk_be_preamble_tx(void *ctx, int16_t *out)
{
    mfsk_modem_t *h = ctx;
    h->tx_n = 0;   /* preamble is always first in a burst */
    h->tx_have_tail = 0;
    mfsk_cplx *pre = (mfsk_cplx *)calloc((size_t)h->P * MFSK_NCAR, sizeof(mfsk_cplx));
    if (!pre) return 0;
    mfsk_generate_preamble(&h->m, pre, h->P);
    int n = mfsk_emit(h, pre, h->P, out, 0);
    free(pre);
    return n;
}

static int mfsk_be_rawdata_tx(void *ctx, int16_t *out, const uint8_t *frame)
{
    mfsk_modem_t *h = ctx;
    int *info = h->info;
    for (int i = 0; i < h->code->K; i++)
        info[i] = (frame[i >> 3] >> (7 - (i & 7))) & 1;   /* MSB-first */

    static int coded[MFSK_LDPC_MAXN];
    mfsk_ldpc_encode(h->code, info, coded);

    /* Scatter the codeword across the burst.  Transmitted slot t carries coded
     * bit ilv[t], so a fade that wipes a run of consecutive symbols damages
     * codeword positions spread over the whole block instead of one contiguous
     * stretch -- which is the difference between "the LDPC fixes it" and "the
     * frame is lost". Slots past N are padding and carry nothing. */
    int nb = h->nb;
    int *cbits = (int *)malloc((size_t)nb * sizeof(int));
    if (!cbits) return 0;
    for (int t = 0; t < nb; t++)
    {
        int j = h->ilv[t];
        cbits[t] = (j < h->code->N) ? coded[j] : 0;
    }

    mfsk_cplx *dat = (mfsk_cplx *)calloc((size_t)h->NPAY * MFSK_NCAR, sizeof(mfsk_cplx));
    if (!dat) { free(cbits); return 0; }
    mfsk_mod(&h->m, cbits, nb, dat);
    int n = mfsk_emit(h, dat, h->NPAY, out, 0);
    free(dat); free(cbits);
    return n;
}

static int mfsk_be_postamble_tx(void *ctx, int16_t *out)
{
    mfsk_modem_t *h = ctx;
    mfsk_cplx *pst = (mfsk_cplx *)calloc((size_t)h->P * MFSK_NCAR, sizeof(mfsk_cplx));
    if (!pst) return 0;
    mfsk_generate_postamble(&h->m, pst, h->P);
    int n = mfsk_emit(h, pst, h->P, out, 1);
    free(pst);
    return n;
}

/* ---- RX --------------------------------------------------------------- */

static int mfsk_be_nin(void *ctx) { return ((mfsk_modem_t *)ctx)->Nofdm; }

/* Downmix rxbuf[0..rxlen) to complex baseband + LPF into h->bf. Non-coherent
 * demod/sync are invariant to the (arbitrary) carrier phase origin. */
static void mfsk_downmix(mfsk_modem_t *h)
{
    /* Incremental: downmix and filter only what arrived since the last call.
     *
     * This used to malloc the whole window and recompute it end to end on every
     * search: 107520 samples, a 1.7 MB allocation, 215k trig calls and a
     * 63-tap FIR over the lot -- 6.8M complex MACs, ~6 times a second.  The RX
     * thread could not keep up, ran at ~42% of real time, and the capture ring
     * dropped audio, so a 13.5 s burst was never contiguous in the window and
     * could not be demodulated however the buffer was sized.  Cost is now
     * proportional to the new samples, not the window (~84x less work here),
     * which is also what makes this viable on 32-bit ARM.
     *
     * The carrier phase is taken from the ABSOLUTE sample index (n_abs), so
     * sliding the buffer does not rotate previously computed samples. */
    for (int i = h->bb_len; i < h->rxlen; i++)
        h->bb[i] = 2.0 * (double)h->rxbuf[i] * fc_phasor_g(h->fcg, h->n_abs + (long)i);
    h->bb_len = h->rxlen;

    /* bf[i] is the filter's output at bb[i * dec] (the receiver's rate,
     * see dec): it needs bb up to i * dec + TAPS/2, so it is final only once
     * that has arrived.  Everything below bf_len is already final and is
     * never recomputed, and the outputs decimation drops are never computed. */
    int D = h->dec;
    int last = (h->bb_len - h->lpf_taps / 2 + D - 1) / D;
    if (last > (h->rxlen + D - 1) / D) last = (h->rxlen + D - 1) / D;
    for (int i = h->bf_len; i < last; i++)
    {
        double complex a = 0;
        for (int k = 0; k < h->lpf_taps; k++)
        {
            int j = i * D - k + h->lpf_taps / 2;
            if (j >= 0 && j < h->bb_len) a += h->lpf[k] * h->bb[j];
        }
        h->bf[i] = a;
    }
    if (last > h->bf_len) h->bf_len = last;
}

/* The payload reads' baseband, bf8, at the full rate up to what bb makes
 * final.  Not bf at the receiver's rate: the FFT's rectangular window
 * spreads every in-band component into sidelobes across the band, and
 * taking every dec-th sample folds the sidelobes 2 kHz away back onto the
 * tones -- on noise, 0.4 dB more in every bin, and at mode 103's floor
 * (-15 dB SNR3k) 13 frames of 40 became none.  The preamble search
 * correlates in time, which folding does not touch: its metric is the same
 * at either rate. */
static void mfsk_full_rate(mfsk_modem_t *h, int from)
{
    if (h->dec == 1) { h->bf8_len = h->bf_len; return; }
    /* Only from where a read can reach: the window holds two bursts, and
     * filtering all of it at 8 kHz was most of a mode-103 frame's decode. */
    if (from < 0) from = 0;
    if (h->bf8_len < from) h->bf8_lo = h->bf8_len = from;
    int lo = from < h->bf8_lo ? from : h->bf8_lo;   /* a read reaching lower: fill below */
    for (int i = lo; i < h->bf8_lo; i++)
    {
        double complex a = 0;
        for (int k = 0; k < h->lpf_taps; k++)
        {
            int j = i - k + h->lpf_taps / 2;
            if (j >= 0 && j < h->bb_len) a += h->lpf[k] * h->bb[j];
        }
        h->bf8[i] = a;
    }
    h->bf8_lo = lo;
    int last = h->bb_len - h->lpf_taps / 2;
    if (last > h->rxlen) last = h->rxlen;
    for (int i = h->bf8_len; i < last; i++)
    {
        double complex a = 0;
        for (int k = 0; k < h->lpf_taps; k++)
        {
            int j = i - k + h->lpf_taps / 2;
            if (j >= 0 && j < h->bb_len) a += h->lpf[k] * h->bb[j];
        }
        h->bf8[i] = a;
    }
    if (last > h->bf8_len) h->bf8_len = last;
}

/* bf at a fractional index: 4-point Lagrange interpolation.  The baseband is
 * filtered to 1 kHz or less at 8 kHz (1250 Hz for the 2 kHz geometry), so it
 * is smooth enough at that order;
 * x - 1 and x + 2 must be in bf. */
static inline double complex bf_at(const mfsk_modem_t *h, double x)
{
    long i = (long)floor(x);
    double t = x - (double)i;
    const double complex *p = &h->bf8[i - 1];
    if (t == 0.0) return p[1];
    return -t * (t - 1.0) * (t - 2.0) / 6.0 * p[0]
         + (t + 1.0) * (t - 1.0) * (t - 2.0) / 2.0 * p[1]
         - (t + 1.0) * t * (t - 2.0) / 2.0 * p[2]
         + (t + 1.0) * t * (t - 1.0) / 6.0 * p[3];
}

/* One symbol's depadded bins, read from bf at pos onwards, one sample every
 * `rate`, with a dial offset of hb half subcarriers undone so the tones land
 * back on their nominal bins.  The phase restarts each symbol, which is
 * harmless: the demod is non-coherent, only the frequency matters. */
static void mfsk_sym_bins(const mfsk_modem_t *h, double pos, double rate, double hb,
                          double complex *dep)
{
    double complex rmv[MFSK_NFFT_MAX], ff[MFSK_NFFT_MAX], sym[MFSK_NFFT_MAX * 2];
    const double complex *src = sym;
    double ph = -M_PI * hb / (double)h->nfft;
    double complex w = cos(ph) + I * sin(ph), p = 1.0;
    if (rate == 1.0 && pos == floor(pos))
    {
        int b = (int)pos;
        if (hb == 0.0)
            src = &h->bf8[b];
        else
            for (int n = 0; n < h->Nofdm; n++, p *= w)
                sym[n] = h->bf8[b + n] * p;
    }
    else
        for (int n = 0; n < h->Nofdm; n++, p *= w)
            sym[n] = bf_at(h, pos + (double)n * rate) * p;
    ofdm_gi_remover(&h->o, src, rmv);
    ofdm_fft(&h->o, rmv, ff);
    ofdm_zero_depadder(&h->o, ff, dep);
}

/* Where the payload starts at sample ratio `rate`.  It is anchored ref
 * symbols from payoff -- the preamble's start (ref P) or the postamble's
 * (ref -NPAY) -- and payoff is where it starts at the nominal rate, so the
 * burst stretches or shrinks about the anchor. */
static double mfsk_pay_start(const mfsk_modem_t *h, int payoff, int ref, double rate)
{
    return (double)payoff + (double)ref * h->Nofdm * (rate - 1.0);
}

/* Is the whole payload, read from start at `rate`, in bf (with the
 * interpolator's reach either side)? */
static int mfsk_pay_fits(const mfsk_modem_t *h, double start, double rate)
{
    return start >= (double)h->bf8_lo + 1.0 &&
           start + (double)(h->NPAY * h->Nofdm - 1) * rate + 2.0 < (double)h->bf8_len;
}

/* How a payload is read: symbol s starts at start + s Nofdm rate, or, from
 * symbol ksplit on, at start2 + s Nofdm rate (a burst with a gap; ksplit is
 * NPAY when there is none). */
typedef struct {
    double start, start2, rate;
    int    ksplit;
} mfsk_read_t;

static mfsk_read_t mfsk_read_one(const mfsk_modem_t *h, double start, double rate)
{
    mfsk_read_t rd = { start, start, rate, h->NPAY };
    return rd;
}

static inline double mfsk_read_pos(const mfsk_modem_t *h, const mfsk_read_t *rd, int s)
{
    return (s < rd->ksplit ? rd->start : rd->start2) + (double)s * h->Nofdm * rd->rate;
}

/* Can every ratio be tried, i.e. is the payload in at the slowest clock? */
static int mfsk_pay_ready(const mfsk_modem_t *h, int payoff, int ref)
{
    double r = 1.0 + MFSK_RATE_MAX;
    double end = mfsk_pay_start(h, payoff, ref, r) + (double)(h->NPAY * h->Nofdm - 1) * r + 2.0;
    return end < (double)h->bf8_len;
}

/* One symbol's strongest tone per stream, summed: how well a position, ratio
 * and offset line its tone up with the bins.  *all (if not NULL) gets every
 * tone bin's energy, which a misplaced window keeps and silence does not. */
static double mfsk_sym_energy(const mfsk_modem_t *h, double pos, double rate, double hb,
                              double *all)
{
    double complex dep[MFSK_NCAR];
    double e = 0.0, a = 0.0;
    mfsk_sym_bins(h, pos, rate, hb, dep);
    for (int st = 0; st < h->m.nStreams; st++)
    {
        double emax = 0.0;
        for (int t = 0; t < h->m.M; t++)
        {
            double complex v = dep[h->m.stream_offsets[st] + t];
            double en = creal(v * conj(v));
            if (en > emax) emax = en;
            a += en;
        }
        e += emax;
    }
    if (all) *all = a;
    return e;
}

/* ...summed over every `every`-th symbol of a payload read. */
static double mfsk_pay_energy(const mfsk_modem_t *h, const mfsk_read_t *rd, double hb, int every)
{
    double e = 0.0;
    for (int s = 0; s < h->NPAY; s += every)
        e += mfsk_sym_energy(h, mfsk_read_pos(h, rd, s), rd->rate, hb, NULL);
    return e;
}

/* The dial offset to an eighth of a subcarrier.
 *
 * Acquisition picks among hypotheses half a subcarrier apart, which leaves up
 * to a quarter of one between the burst and the bins it is read on.  That
 * quarter costs a lot: the tone's energy leaks into its neighbours, and at
 * SNR3k -14 dB the 15.625 Hz geometry delivered 37/40 bursts on a hypothesis
 * and 14/40 between two (the 31.25 Hz one loses the same way at its own floor).
 * So the payload is read at the hypothesis and at a quarter and an eighth of
 * a subcarrier either side, and the offset whose strongest tones carry the
 * most energy over the whole payload wins: hundreds of symbols choose it
 * reliably where the preamble's few could not. */
static double mfsk_refine_hb(const mfsk_modem_t *h, const mfsk_read_t *rd, double hb0)
{
    double best_e = -1.0, best_hb = hb0;
    for (int k = -2; k <= 2; k++)
    {
        double hb = hb0 + 0.25 * k;
        double e = mfsk_pay_energy(h, rd, hb, 1);
        if (e > best_e) { best_e = e; best_hb = hb; }
    }
    return best_hb;
}

/* The sample ratio, from the payload: every MFSK_RATE_STEP over +/-
 * MFSK_RATE_MAX on every other symbol, then half a step either side of the
 * best, and the ratio last decoded at, on all of them.  The frequency stays
 * acquisition's: a clock error shifts 1500 Hz by far more than it spreads
 * the tones about it, and that shift is what acquisition found. */
static double mfsk_search_rate(const mfsk_modem_t *h, int payoff, int ref, long key)
{
    int K = (int)lround(MFSK_RATE_MAX / MFSK_RATE_STEP);
    double best_e = -1.0, best = 1.0;
    for (int k = -K; k <= K; k++)
    {
        double r = 1.0 + k * MFSK_RATE_STEP, st = mfsk_pay_start(h, payoff, ref, r);
        if (!mfsk_pay_fits(h, st, r)) continue;
        mfsk_read_t rd = mfsk_read_one(h, st, r);
        double e = mfsk_pay_energy(h, &rd, h->freq_hb * r, 2);
        if (e > best_e) { best_e = e; best = r; }
    }
    double cand[4] = { best - 0.5 * MFSK_RATE_STEP, best, best + 0.5 * MFSK_RATE_STEP,
                       h->dm_key == key ? h->dm_rate : best };
    best_e = -1.0;
    double pick = best;
    for (int c = 0; c < 4; c++)
    {
        double r = cand[c], st = mfsk_pay_start(h, payoff, ref, r);
        if (!mfsk_pay_fits(h, st, r)) continue;
        mfsk_read_t rd = mfsk_read_one(h, st, r);
        double e = mfsk_pay_energy(h, &rd, h->freq_hb * r, 1);
        if (e > best_e) { best_e = e; pick = r; }
    }
    return pick;
}

/* Info bits -> bytes (MSB-first, matching TX), then the CRC16 over the
 * payload (all but the last 2) against its trailer -- FreeDV's contract. */
static int mfsk_frame_crc_ok(mfsk_modem_t *h, const int *bits, uint8_t *bytes_out)
{
    size_t nbytes = h->frame_bytes;
    for (size_t by = 0; by < nbytes; by++)
    {
        uint8_t v = 0;
        for (int bit = 0; bit < 8; bit++)
            v = (uint8_t)((v << 1) | (bits[by * 8 + bit] & 1));
        bytes_out[by] = v;
    }
    uint16_t crc = freedv_gen_crc16(bytes_out, (int)(nbytes - 2));
    uint16_t got = (uint16_t)((bytes_out[nbytes - 2] << 8) | bytes_out[nbytes - 1]);
    if (h->crc_seed && (uint16_t)(crc ^ h->crc_seed) == got)
        h->rx_seeded = 1;
    else if ((!h->crc_seed || h->crc_accept_plain) && crc == got)
        h->rx_seeded = 0;
    else
        return 0;
    return 1;
}

/* The median of n values (sorts them). */
static int mfsk_cmp_d(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}
static double mfsk_median(double *v, int n)
{
    if (n <= 0) return 0.0;
    qsort(v, (size_t)n, sizeof(double), mfsk_cmp_d);
    return n & 1 ? v[n / 2] : 0.5 * (v[n / 2 - 1] + v[n / 2]);
}

/* A few parity errors can remain when all info bits are right. But a
 * completely failed decode can pass CRC16 by chance, especially over
 * several timing hypotheses. Apply both checks to every attempt. */
static int mfsk_decode_llrs(mfsk_modem_t *h, uint8_t *bytes_out)
{
    int out_bits[MFSK_LDPC_MAXK];
    return mfsk_ldpc_candidate_ws(h->ldpc, h->code, h->llr_di, out_bits, 50) &&
           mfsk_frame_crc_ok(h, out_bits, bytes_out);
}

/* Demod and decode the payload as rd reads it, the dial offset refined about
 * acquisition's.  Leaves the LLRs in llr_di and what it did in dm_*; returns
 * whether the frame passed its CRC (bytes_out filled). */
static int mfsk_decode_at(mfsk_modem_t *h, long key, const mfsk_read_t *rd, uint8_t *bytes_out)
{
    double rate = rd->rate;
    double hb = mfsk_refine_hb(h, rd, h->freq_hb * rate);

    /* SNR: per symbol, the strongest tone bin of each stream (signal + noise)
     * against the noise in that stream's own band: the median of its other
     * tones' bins, the strongest's two neighbours left out for its leakage.
     * The median, as the bins hold exponentially distributed noise energy, is
     * ln 2 of their mean (MFSK_SNR_MEDIAN); it also leaves out one bin that
     * a stray carrier or the last symbol's echo lifts.  Until 1.9.27 the noise
     * was the bins outside every stream's band, which on the 2 kHz geometry
     * lie below 470 Hz and above 2470 Hz: outside a radio's SSB filter, so the
     * reading took the filter's skirts (+2.5 dB behind a 300-2700 Hz one) and
     * any hum (10-15 dB low with mains hum 10 dB over the noise).  On air
     * MFSK2K read 6.6-7.3 dB over DATAC16 in the same sessions at K7EK and
     * KG9NI, 12.3 dB under at VE4KLM, where every MFSK2K frame decoded read
     * -7 to -15 dB and 18 of 21 "below the control mode" came from one. */
    double snr_s = 0.0, snr_n = 0.0;
    double seg_s[MFSK_FADE_SEGS] = {0}, seg_n[MFSK_FADE_SEGS] = {0};
    for (int s = 0; s < h->NPAY; s++)
    {
        double complex dep[MFSK_NCAR];
        mfsk_sym_bins(h, mfsk_read_pos(h, rd, s), rate, hb, dep);
        for (int k = 0; k < MFSK_NCAR; k++)
        {
            h->rb[s * MFSK_NCAR + k].re = creal(dep[k]);
            h->rb[s * MFSK_NCAR + k].im = cimag(dep[k]);
        }
        for (int st = 0; st < h->m.nStreams; st++)
        {
            double e[MFSK_NCAR], off[MFSK_NCAR], emax = 0.0;
            int tmax = 0, n = 0;
            for (int t = 0; t < h->m.M; t++)
            {
                double complex v = dep[h->m.stream_offsets[st] + t];
                e[t] = creal(v * conj(v));
                if (e[t] > emax) { emax = e[t]; tmax = t; }
            }
            for (int t = 0; t < h->m.M; t++)
                if (t < tmax - 1 || t > tmax + 1) off[n++] = e[t];
            double nbin = mfsk_median(off, n) / MFSK_SNR_MEDIAN;
            snr_s += emax - nbin;
            snr_n += nbin;
            seg_s[s * MFSK_FADE_SEGS / h->NPAY] += emax - nbin;
            seg_n[s * MFSK_FADE_SEGS / h->NPAY] += nbin;
        }
    }
    /* How the frame's SNR moves within it: the spread (dB, standard
     * deviation) of its eighths' readings.  Through the real modem (MFSK2K
     * and the floor, 40 frames a cell, on this in-band noise) white noise
     * spread 0.09-0.48 dB from +3 dB down to -11 dB, 316 frames of 316 under
     * 0.6; Watterson poor, moderate and good under 0.6 in 7 frames of 595
     * (p10 0.63-2.35).  A fade shows inside one frame, where the readings
     * between frames need several frames to tell (carousel, link_steady). */
    {
        double sum = 0.0, sq = 0.0;
        for (int g = 0; g < MFSK_FADE_SEGS; g++)
        {
            double l = seg_n[g] > 0.0 && seg_s[g] > 0.0 ? seg_s[g] / seg_n[g] : 1e-4;
            double db = 10.0 * log10(l < 1e-4 ? 1e-4 : l);
            sum += db;
            sq += db * db;
        }
        double m = sum / MFSK_FADE_SEGS;
        h->dm_fade = sqrt(fmax(0.0, sq / MFSK_FADE_SEGS - m * m));
    }
    mfsk_demod(&h->m, h->rb, h->nb, h->llr);
    for (int t = 0; t < h->nb; t++)
    {
        int j = h->ilv[t];
        if (j < h->code->N) h->llr_di[j] = h->llr[t];   /* undo the scatter */
    }
    h->dm_key = key;
    h->dm_rate = rate;
    h->dm_hb = hb;
    h->dm_snr_s = snr_s;
    h->dm_snr_n = snr_n;

    return mfsk_decode_llrs(h, bytes_out);
}

/* A burst with a gap (MFSK_SLIP_MIN): its payload read from the preamble's
 * place up to symbol k and from the postamble's from k on.  Read at the
 * ratio the last frame came at, not the one just searched: a gap moves the
 * payload, not the clock, and the search bends the clock to spread a gap
 * over the burst.
 *
 * k is first where the strongest tones carry the most energy: each symbol's
 * on both placements is one pass over the payload, and the best k one sum.
 * That fails for a gap of about a whole number of symbols: then both
 * placements line a window up with a symbol everywhere, one of them the
 * neighbour's, and every k scores alike (a 300-sample gap in a 320-sample
 * symbol: k came out 1 of 320).  The gap itself is silence, though, and the
 * symbol holding it has less energy in its tone bins on any placement, so
 * that symbol and the next are tried as well.  A gap that took samples out
 * (a lost packet on a network audio path) leaves no silence: for one of
 * about a whole number of symbols -- within a guard interval of it -- k is
 * also tried at every eighth of the payload, and a k that far off misreads
 * at most a sixteenth of the symbols, which the code corrects.  The CRC
 * picks.  Returns whether a read decoded (as mfsk_decode_at). */
static int mfsk_try_split(mfsk_modem_t *h, long key, int payoff, int ref, int pre_payoff,
                          uint8_t *bytes_out)
{
    double r = h->rate, hb = h->freq_hb * r;
    double a = mfsk_pay_start(h, pre_payoff, h->P, r);
    double b = mfsk_pay_start(h, payoff, ref, r);
    double d = fabs(b - a);
    if (d < MFSK_SLIP_MIN || d > (double)(MFSK_SLIP_MAX_SYMB * h->Nofdm))
        return 0;
    if (!mfsk_pay_fits(h, a, r) || !mfsk_pay_fits(h, b, r))
        return 0;
    double *ea = malloc((size_t)h->NPAY * 3 * sizeof(double));
    if (!ea)
        return 0;
    double *eb = ea + h->NPAY, *ta = eb + h->NPAY, tot_b = 0.0;
    for (int s = 0; s < h->NPAY; s++)
    {
        double off = (double)s * h->Nofdm * r;
        ea[s] = mfsk_sym_energy(h, a + off, r, hb, &ta[s]);
        eb[s] = mfsk_sym_energy(h, b + off, r, hb, NULL);
        tot_b += eb[s];
    }
    /* sum_{s<k} ea + sum_{s>=k} eb, for k = 1 .. NPAY-1 (0 and NPAY are the
     * two single placements, already read) */
    double run = tot_b, best = -1.0;
    int k_best = 1, s_dip = 1;
    for (int k = 1; k < h->NPAY; k++)
    {
        run += ea[k - 1] - eb[k - 1];
        if (run > best) { best = run; k_best = k; }
        if (ta[k] < ta[s_dip]) s_dip = k;
    }
    free(ea);
    int cand[3 + 7] = { k_best, s_dip, s_dip + 1 }, nc = 3, pass = 0;
    double res = fmod(d, (double)h->Nofdm), gi = (double)(h->Nofdm - h->nfft);
    if (d >= h->Nofdm - gi && (res < gi || res > h->Nofdm - gi))
        for (int e = 1; e < 8; e++)
            cand[nc++] = e * h->NPAY / 8;
    for (int c = 0; c < nc && !pass; c++)
    {
        int k = cand[c], seen = 0;
        for (int j = 0; j < c; j++) seen |= cand[j] == k;
        if (k < 1 || k >= h->NPAY || seen)
            continue;
        mfsk_read_t rd = { a, b, r, k };
        pass = mfsk_decode_at(h, key, &rd, bytes_out);
    }
    return pass;
}

/* Demod one MFSK burst whose payload starts at bf[payoff] at the nominal
 * rate, anchored ref symbols from there (mfsk_pay_start), decode LDPC, verify
 * CRC16.  Returns frame_bytes on success (bytes_out filled), else 0.
 *
 * It is read first at the sample ratio the last frame came at, as soon as
 * that much of it is in, so a frame from a well-clocked peer costs what it
 * always did.  Only if that fails, once the burst is in at the slowest ratio
 * searched (mfsk_pay_ready -- the caller treats the anchor as settled from
 * then on), is the ratio searched and the frame read again at the best one
 * if that differs.  And if that fails too and the burst's other anchor
 * placed the payload elsewhere (pre_payoff, the preamble's payload start, or
 * -1), it is read once more with a switch between the two (mfsk_try_split). */
static int mfsk_try_split(mfsk_modem_t *h, long key, int payoff, int ref, int pre_payoff,
                          uint8_t *bytes_out);
static int mfsk_try_payload(mfsk_modem_t *h, int payoff, int ref, int pre_payoff,
                            uint8_t *bytes_out, bool combine)
{
    long key = h->n_abs + (long)payoff;
    int pass = 0;
    if (h->dm_key != key)
    {
        double st = mfsk_pay_start(h, payoff, ref, h->rate);
        if (!mfsk_pay_fits(h, st, h->rate))
            return 0;
        mfsk_read_t rd = mfsk_read_one(h, st, h->rate);
        pass = mfsk_decode_at(h, key, &rd, bytes_out);
    }
    if (!pass)
    {
        if (!mfsk_pay_ready(h, payoff, ref))
            return 0;
        double r = mfsk_search_rate(h, payoff, ref, key);
        if (h->dm_key != key || r != h->dm_rate)
        {
            mfsk_read_t rd = mfsk_read_one(h, mfsk_pay_start(h, payoff, ref, r), r);
            pass = mfsk_decode_at(h, key, &rd, bytes_out);
        }
    }
    if (!pass && pre_payoff >= 0)
        pass = mfsk_try_split(h, key, payoff, ref, pre_payoff, bytes_out);

    /* HARQ Chase combining across separated bursts.
     *
     * A chunked CALL keys the same codeword several times with unkeyed gaps
     * between copies, so the caller can listen for an early ACCEPT.  Each copy
     * alone is far too weak at the fringe; summing their LLRs is what makes
     * the sequence equivalent to one long burst.  Measured on flat Rayleigh at
     * equal airtime, gapped copies match a contiguous burst and beat it at
     * 0.1 Hz (FER 0.050 vs 0.133 at SNR3k -15 dB) because the copies
     * decorrelate across fades instead of sitting inside one.
     *
     * Decode the single shot FIRST and only fall back to the combined buffer
     * when it fails: a good copy must never be corrupted by summing it with
     * stale ones -- that ordering mistake once turned HARQ into a data-plane
     * outage here (issue #223 lineage), so it is deliberate.  The copy summed
     * is the one read at the best sample ratio found (llr_di, dm_*).
     */
    /* A failed extra frequency guess is not another received copy. */
    if (h->harq_on && (combine || pass))
    {
        /* Bound what may be summed together.
         *
         * The accumulator has no way to know which codeword a copy belongs to:
         * it sums LLRs BEFORE the decode, and a listening station has no
         * session yet, so consecutive CALLs from different callers would
         * otherwise pile into one sum.  That cannot produce a wrong frame --
         * single-shot is decoded first and the CRC16 gate below rejects
         * garbage -- but a stale sum quietly wastes the combining opportunity
         * for every later copy, which is the whole point of having it.
         *
         * So discard an accumulation that has grown too old or too deep and
         * start fresh from the current copy.  MFSK CALL retries arrive about
         * one retry_interval apart (18 s), so a window of a few intervals
         * keeps a genuine retry sequence together while ensuring an abandoned
         * one cannot poison the next caller. */
        uint64_t now = mfsk_now_ms();
        if (h->harq_copies > 0 &&
            (h->harq_copies >= MFSK_HARQ_MAX_COPIES ||
             now - h->harq_first_ms > MFSK_HARQ_WINDOW_MS))
        {
            memset(h->llr_acc, 0, (size_t)h->code->N * sizeof(float));
            h->harq_copies = 0;
        }
        if (h->harq_copies == 0)
            h->harq_first_ms = now;

        for (int i = 0; i < h->code->N; i++) h->llr_acc[i] += h->llr_di[i];
        h->harq_copies++;
        if (!pass && h->harq_copies > 1)
        {
            /* Average, not raw sum: the min-sum decoder is scale-sensitive,
             * so a growing magnitude changes its behaviour as copies pile up. */
            float inv = 1.0f / (float)h->harq_copies;
            for (int i = 0; i < h->code->N; i++) h->llr_di[i] = h->llr_acc[i] * inv;
            pass = mfsk_decode_llrs(h, bytes_out);
        }
        if (pass)
        {
            memset(h->llr_acc, 0, (size_t)h->code->N * sizeof(float));
            h->harq_copies = 0;
            h->harq_first_ms = 0;
        }
    }
    if (!pass)
        return 0;

    /* The SNR used to be the mean |LLR|, which saturates (it read +5 at -9 dB
     * and at +7 dB alike on the air).  Now: tone energy over bin noise,
     * summed over the streams' tones, referred to 3 kHz. */
    {
        double lin = h->dm_snr_n > 0.0 ? h->dm_snr_s / h->dm_snr_n * h->m.nStreams : 0.0;
        if (lin < 1e-4) lin = 1e-4;
        h->last_snr = (float)(10.0 * log10(lin) + h->snr_bin_to_3k_db + MFSK_SNR_CAL_DB);
        h->last_fade = (float)(h->dm_fade > 0.0 ? h->dm_fade : 0.01);   /* 0 means unknown */
    }
    /* The next burst is read at this one's ratio first.  The offset is
     * reported as it reached us: in the receiver's own samples, of the burst's
     * centre.  The spectrum is mirrored at baseband (see MFSK_FC), so a burst
     * above nominal reads as a negative hb. */
    h->rate = h->dm_rate;
    h->foff_hz = (float)(-h->dm_hb * 0.5 * MFSK_FS / (double)h->nfft / h->dm_rate + 0.0);
    h->foff_valid = 1;
    return (int)h->frame_bytes;
}

/* How far back an incremental search starts behind where the last one ended. */
#define SCAN_OVERLAP_SYMB 2

/* Losing the preamble also loses the dial estimate. After both
 * ordinary searches miss, try the best shifted tail once, and only
 * where the payload before it can still fit in the window. */
static int mfsk_shifted_tail(mfsk_modem_t *h, int reach8, int *pay8, uint8_t *out)
{
    /* A weak nominal match can be an alias of the true tail. Do not
     * let the nominal search advance this one past that candidate. */
    long rel = h->pst_shift_scan_abs - h->b_abs - (long)SCAN_OVERLAP_SYMB * h->Nr;
    int from = rel > 0 ? (int)(rel / h->Nr) : 0;
    h->pst_shift_scan_abs = h->b_abs + (long)(h->bf_len / h->Nr - h->pstN) * h->Nr;
    int first = h->NPAY - (int)ceil(h->NPAY * MFSK_RATE_MAX) - 1;
    if (from < first) from = first;
    int best = -1, hb = 0;
    double score = -1.0;
    for (int i = 1; i <= 2 * h->pst_span; i++)
    {
        double val = 0.0;
        int pos = mfsk_sync_search(h->bf, h->bf_len, 1, h->pstT + i * h->pstN * h->Nr,
                                   h->pstE, h->pstN, h->Nr, from, &val);
        if (pos >= 0 && h->b_abs + pos > h->pst_shift_abs && val > score)
        {
            best = pos;
            hb = (i & 1) ? -(i + 1) / 2 : i / 2;
            score = val;
        }
    }
    if (best < 0) return 0;

    /* The LLR cache is keyed by position, not frequency. Do not reuse
     * it across the change, or accumulate a failed hypothesis as a copy. */
    h->pst_shift_abs = h->b_abs + best + h->Nr;
    int saved = h->freq_hb;
    h->freq_hb = hb;
    h->dm_key = -1;
    int pay = (best - h->NPAY * h->Nr) * h->dec;
    mfsk_full_rate(h, pay - reach8);
    int n = mfsk_try_payload(h, pay, -h->NPAY, -1, out, false);
    if (n > 0)
        *pay8 = pay;
    else
    {
        h->freq_hb = saved;
        h->dm_key = -1;
    }
    return n;
}

/* Carrier sense: is a burst on the air now?  The search above looks only at
 * preambles whose payload has all arrived -- nothing earlier can be decoded --
 * so on its own it notices a 13.5 s burst in its last few symbols, and the ARQ,
 * reading "no sync" as "nobody transmitting", keyed over the peer's frame (an
 * idle receiver answered its application mid-burst on air, and the two ends
 * then collided every round).  This looks where that search does not: at
 * preambles still followed by an incomplete payload.  Only the samples added
 * since the last look are new, so each look correlates a few symbols' worth,
 * and once a preamble is found it is tracked until its payload is resident,
 * where the search above takes over. */
#define CS_OVERLAP_SYMB 1
/* A burst that fails reads to carrier sense as the head of the next.  A decode
 * clears the window and the burst with it; a failed one stays in view, and a
 * preamble match on its last symbols then held sync for a burst's length after
 * the sender had unkeyed: on air (KG9NI, 2026-11-27 02:44:10Z, K7EK's
 * two-frame floor round, the second lost) the carousel's turn waited 13.5 s on
 * it, and K7EK's BBS hung up as the reply went out.  The postamble is the
 * preamble shifted a quarter of the band, so no dial offset aligns the two
 * (mfsk.c), but a time offset does: at M=32 the preamble's tones 4 20 12 28
 * against the postamble's 12 28 20 4, two symbols early, put two of the four
 * on it; and once the burst's own preamble is resident carrier sense looks
 * afresh at its last few symbols, where a payload's tones can make the rest of
 * a match.  So a match from 2P symbols before the failed burst's postamble up
 * to half a symbol past its start is that burst.  No later: a match starting
 * after the postamble does overlaps it in one tone at most, and the next
 * burst's preamble, back to back, starts P symbols on -- at a sample clock
 * off by c, P - 320 c symbols on, so an edge at P - 1/2 left the next burst
 * unsensed from 0.2 % off (sim: none of it at -0.3 to -1.5 %), where the
 * clock search allows 2 % (MFSK_RATE_MAX).  The postamble is where the
 * failed payload (pre_fail_abs) puts it, at the clock the last decoded burst
 * measured (h->rate).  Not pst_tried_abs: the same alias, the other way, has
 * the postamble search place a "postamble" two symbols into the next burst's
 * preamble (sim: the next burst's carrier sense lost for 88 % of it).
 * Only the failed burst's tail: a burst can hold another station's preamble
 * (that overlap is often why it failed), which carrier sense must see. */
static long mfsk_cs_past_tail(const mfsk_modem_t *h, long at_abs)
{
    if (h->pre_fail_abs < 0 && h->anchor_abs < 0)
        return at_abs;
    long span = lround((double)h->NPAY * h->Nr * h->rate);
    long before = 2L * h->P * h->Nr;
    if (h->pre_fail_abs >= 0)
    {
        long pst = h->pre_fail_abs / h->dec + span;   /* full-rate payload start */
        if (at_abs >= pst - before && at_abs <= pst + h->Nr / 2)
            at_abs = pst + h->Nr / 2 + 1;
    }
    /* Sync can drop before the final clock trial is ready. A new match
     * two symbols before the predicted postamble then re-arms a whole
     * burst. Until CRC failure is known, reject only that alias (within
     * one cyclic prefix), not a whole tail or a carrier still held: the
     * next station may already be sending. anchor_abs is a preamble
     * start in receiver samples. */
    if (!h->last_sync && h->anchor_abs >= 0)
    {
        long alias = h->anchor_abs + (long)(h->P - 2) * h->Nr + span;
        if (at_abs >= alias - h->orx.Ngi && at_abs <= alias + h->orx.Ngi)
            at_abs = alias + h->orx.Ngi + 1;
    }
    return at_abs;
}

/* Record a carrier hit (input samples) for the tests: the last 16 are kept, in a ring. */
static void mfsk_cs_hit(mfsk_modem_t *h, long abs_)
{
    h->cs_hit_abs[h->cs_nhits % 16] = abs_ * h->dec;
    h->cs_nhits++;
}

static void mfsk_cs_add(mfsk_modem_t *h, long pos);

/* For the tests: hold a carrier at an input sample, as a phantom hit inside a lost payload
 * would be held (it is released again when its window shows no preamble there). */
void mfsk_carrier_plant(void *ctx, long input_sample)
{
    mfsk_modem_t *h = ctx;
    mfsk_cs_add(h, input_sample / h->dec);
}

/* The last hits, oldest first: at most 16, and at most `max` (the latest of them). */
int mfsk_carrier_hits(void *ctx, long *out, int max)
{
    const mfsk_modem_t *h = ctx;
    int have = h->cs_nhits < 16 ? h->cs_nhits : 16;
    int n = have < max ? have : max;
    for (int i = 0; i < n; i++) out[i] = h->cs_hit_abs[(h->cs_nhits - n + i) % 16];
    return n;
}

/* Is the cached carrier at *abs_p still arriving -- and still there?  A hit INSIDE a lost
 * burst's payload (320 symbols of waveform present a preamble shape somewhere) arms a
 * carrier that then outlives the burst by a whole phantom length (sim: 21.1 s past a lost
 * MFSK500 frame at -4 dB, on the nominal clock too, #691).  The cached position is
 * re-correlated over a few symbols each side: a real preamble is still there, a phantom's
 * often is not, and it is released.  Clears *abs_p when the carrier is gone. */
static int mfsk_cs_alive(mfsk_modem_t *h, long *abs_p, bool *judged, long end_abs, int burst)
{
    if (*abs_p < 0) { *judged = false; return 0; }
    if (*abs_p >= h->b_abs && *abs_p + burst > end_abs && mfsk_cs_past_tail(h, *abs_p) == *abs_p)
    {
        /* The verdict is fixed once the whole window is in view (0 flips in 10,023
         * re-correlations, #802 review): decide it once and hold it, as the cost of
         * correlating every hypothesis every look was up to 3.7x the simulation's CPU. */
        if (*judged) return 1;
        /* The window starts 2 symbols before the hit and no earlier: a preamble-shaped
         * stretch 2 to 4 symbols before it, common in a lost payload, would be the first
         * match, land outside the tolerance and release a real burst (#802 review). */
        const int W = 2;                    /* symbols of margin each side of the hit */
        long rel = *abs_p - h->b_abs;
        int wlo = (int)rel - W * h->Nr, whi = (int)rel + (h->P + W) * h->Nr;
        if (wlo < 0 || whi > h->bf_len)
            return 1;                        /* cannot look: do not drop a possibly-real burst */
        for (int hy = 0; hy < h->nhyp; hy++)
        {
            double m = 0.0;
            int o = mfsk_sync_search(h->bf + wlo, whi - wlo, 1, h->preT_hyp[hy], h->preE,
                                     h->preN, h->Nr, 0, &m);
            if (o >= 0 && labs((long)o - (long)W * h->Nr) <= 2L * h->Nr)
            {
                *judged = true;
                return 1;
            }
        }
    }
    *abs_p = -1;
    *judged = false;
    return 0;
}

/* The best preamble from from_abs to the end of the window, over the dial hypotheses:
 * its offset from from_abs, -1 if none, -2 if too little is in view to look.  With the
 * peer's dial locked (freq_locked, from a decode until a payload fails its CRC) only that
 * hypothesis is searched -- also while a burst is held: searching them all there accepted
 * weak matches (metric 0.09-0.24) on other dials inside a lost payload and held sync for
 * 10 s at 30 dB (test_mfsk_modem_no_carrier_after_a_lost_frame, case 0), where a real
 * burst scores 0.5-0.9.  So another station's burst at another dial offset goes unsensed
 * while the lock stands (#802 review, open). */
static int mfsk_cs_best(mfsk_modem_t *h, long from_abs)
{
    int base = (int)(from_abs - h->b_abs), len = h->bf_len - base, best = -1;
    if (len < (h->P + 1) * h->Nr)
        return -2;
    double best_metric = -1.0;
    for (int hy = 0; hy < h->nhyp; hy++) {
        if (h->freq_locked && hy != h->freq_hb - h->hyp_lo) continue;
        double m = 0.0;
        int o = mfsk_sync_search(h->bf + base, len, 1, h->preT_hyp[hy], h->preE, h->preN,
                                 h->Nr, 0, &m);
        if (o >= 0 && m > best_metric) { best_metric = m; best = o; }
    }
    return best;
}

/* Look again past each excluded tail (one failed and one still settling,
 * possibly overlapping), from where the next burst's preamble can
 * start; *from_abs moves there.  The offset from *from_abs, -1 if none (or too little is in
 * view).  The held and unheld looks both use it: a real preamble later in the same window
 * than an alias at the lost burst's postamble must not go unexamined (#802 review). */
static int mfsk_cs_find(mfsk_modem_t *h, long *from_abs)
{
    int best = -1;
    for (int pass = 0; pass < 3; pass++) {
        best = mfsk_cs_best(h, *from_abs);
        if (best == -2) { best = -1; break; }
        if (best < 0) break;
        long hit = *from_abs + best;
        long next = mfsk_cs_past_tail(h, hit);
        if (next == hit) break;
        *from_abs = next;
        best = -1;
    }
    return best;
}

/* Hold a carrier found at pos (decimated samples) in a slot of its own: a free one, or
 * else the one that expires first, so a hit is never dropped unseen (all 8 taken: eight
 * phantoms in one payload).  A slot's own burst expires in order of where it began. */
static void mfsk_cs_add(mfsk_modem_t *h, long pos)
{
    int slot = -1;
    for (int i = 0; i < MFSK_CS_SLOTS; i++)
        if (h->carrier2_abs[i] < 0) { slot = i; break; }
    if (slot < 0) {
        slot = 0;
        for (int i = 1; i < MFSK_CS_SLOTS; i++)
            if (h->carrier2_abs[i] < h->carrier2_abs[slot]) slot = i;
    }
    h->carrier2_abs[slot] = pos;
    h->carrier2_judged[slot] = false;
    h->carrier2_cont[slot] = false;
    mfsk_cs_hit(h, pos);
}

/* How much of K symbols' energy sits in each stream's strongest tone bin, read on the bins
 * of dial hypothesis hy, from bf[from] on, symbol by symbol on x's own grid.  A burst puts
 * one tone of M per stream and symbol up, so the share is high; noise spreads its energy over
 * all M bins, and the strongest of M exponentials is H_M / M of the sum on average (H_M the
 * harmonic number).  A ratio of two energies of the same stretch: a gain control, which
 * scales both alike, cannot move it, and neither can the level of the audio before.
 * Returns the share divided by H_M / M (1 for noise), or -1 when the stretch is not in bf. */
static double mfsk_cs_tone_share(const mfsk_modem_t *h, long from, int K, int hy)
{
    if (from < 0 || from + (long)K * h->Nr + h->Nr > h->bf_len)
        return -1.0;
    double hb = (double)(h->hyp_lo + hy);
    double emax_sum = 0.0, etot = 0.0;
    for (int s = 0; s < K; s++) {
        double complex sym[MFSK_NFFT_MAX * 2], rmv[MFSK_NFFT_MAX], ff[MFSK_NFFT_MAX], dep[MFSK_NCAR];
        double ph = -M_PI * hb / (double)h->nfft_r;
        double complex w = cos(ph) + I * sin(ph), p = 1.0;
        for (int n = 0; n < h->Nr; n++, p *= w)
            sym[n] = h->bf[from + (long)s * h->Nr + n] * p;
        ofdm_gi_remover(&h->orx, sym, rmv);
        ofdm_fft(&h->orx, rmv, ff);
        ofdm_zero_depadder(&h->orx, ff, dep);
        for (int st = 0; st < h->m.nStreams; st++) {
            double emax = 0.0;
            for (int t = 0; t < h->m.M; t++) {
                double complex v = dep[h->m.stream_offsets[st] + t];
                double e = creal(v * conj(v));
                etot += e;
                if (e > emax) emax = e;
            }
            emax_sum += emax;
        }
    }
    if (etot <= 0.0)
        return -1.0;
    double hm = 0.0;
    for (int t = 1; t <= h->m.M; t++) hm += 1.0 / t;
    return (emax_sum / etot) / (hm / (double)h->m.M);
}

/* The continuation test (#691, #802 follow-up).  A carrier x that began inside another held
 * burst (its host) is still on the air once the host has ended and its postamble has gone by;
 * a phantom -- a preamble-shaped stretch of the host's payload -- is noise there.  Once that
 * stretch is in view, read CS_CONT_K of x's symbols on its own grid and compare how much of
 * their energy sits in each stream's strongest tone bin with what noise gives
 * (mfsk_cs_tone_share): a burst puts one tone of M up per symbol, noise spreads over all M.
 * A share under CS_CONT_SHARE times the noise's: x was a phantom.  It is a ratio of two
 * energies of the same stretch, so a receiver's gain control, which a comparison with the
 * audio before the host cannot allow for, does not move it.
 * 1: x is a burst, 0: a phantom (release it), -1: no verdict -- yet, or at all (no host known,
 * the burst ends before the stretch, the stretch is not in the window).  x stays held on -1:
 * a real burst must not be released for want of evidence.  The hosts are the other held
 * carriers that began before x, and the one that expired (cs_gone_start).
 * Only the narrow (MFSK500) geometry is judged: there a phantom can hold sync for several
 * seconds, and the test's gain is almost all there.  On the wider modes it loses a real station
 * in a slow fade (MFSK2K at -3 dB, 0.2 Hz: 9 of 36 runs against 3 without the test, #820
 * review), so x stays held as it did before the test. */
#define CS_CONT_K      32      /* symbols of power compared (K=16 at 1.12 released real bursts at -10 dB) */
#define CS_CONT_SHARE  1.30    /* tone share over what noise gives (1.0): phantoms read 0.95-1.14 in 92 looks, real bursts 1.18 and up, most 2 and up */
#define CS_CONT_MARGIN 12      /* symbols past the host's postamble before the stretch begins */
static int mfsk_cs_continues(const mfsk_modem_t *h, int self, long x, int burst)
{
    if (h->lpf_taps != MFSK_LPF_NARROW_TAPS)
        return -1;
    long host_start = -1, host_end = -1;
    long cand[MFSK_CS_SLOTS + 2];
    int n = 0;
    cand[n++] = h->carrier_abs;
    for (int j = 0; j < MFSK_CS_SLOTS; j++)
        if (j != self) cand[n++] = h->carrier2_abs[j];
    cand[n++] = h->cs_gone_start;
    for (int j = 0; j < n; j++)
        if (cand[j] >= 0 && cand[j] < x) {
            if (host_start < 0 || cand[j] < host_start) host_start = cand[j];
            if (cand[j] + burst > host_end) host_end = cand[j] + burst;
        }
    if (host_start < 0)
        return -1;
    host_end += (long)(h->P + CS_CONT_MARGIN) * h->Nr;
    long n0 = (host_end - x + h->Nr - 1) / h->Nr;       /* symbols into x where the stretch begins */
    if (n0 < h->P) n0 = h->P;
    if (n0 + CS_CONT_K > h->P + h->NPAY)
        return -1;                                       /* x ends before there is a stretch past the host */
    long from = x - h->b_abs + n0 * h->Nr;
    double share = -1.0;
    for (int hy = 0; hy < h->nhyp; hy++) {
        if (h->freq_locked && hy != h->freq_hb - h->hyp_lo) continue;
        double q = mfsk_cs_tone_share(h, from, CS_CONT_K, hy);
        if (q > share) share = q;
    }
    if (share < 0.0)
        return -1;
    return share >= CS_CONT_SHARE ? 1 : 0;
}

static int mfsk_carrier_sense(mfsk_modem_t *h, int search_len)
{
    int burst = (h->P + h->NPAY) * h->Nr;
    long end_abs = h->b_abs + h->bf_len;
    long was = h->carrier_abs;
    int held = mfsk_cs_alive(h, &h->carrier_abs, &h->carrier_judged, end_abs, burst);
    long latest = held ? h->carrier_abs : -1;
    if (!held && was >= 0 && was + burst <= end_abs) h->cs_gone_start = was;
    for (int i = 0; i < MFSK_CS_SLOTS; i++) {
        long was2 = h->carrier2_abs[i];
        if (mfsk_cs_alive(h, &h->carrier2_abs[i], &h->carrier2_judged[i], end_abs, burst)) {
            if (!h->carrier2_cont[i]) {
                int v = mfsk_cs_continues(h, i, h->carrier2_abs[i], burst);
                if (v == 0) { h->carrier2_abs[i] = -1; h->carrier2_judged[i] = false; continue; }
                if (v > 0) h->carrier2_cont[i] = true;
            }
            held = 1;
            if (h->carrier2_abs[i] > latest) latest = h->carrier2_abs[i];
        } else if (was2 >= 0 && was2 + burst <= end_abs && (h->cs_gone_start < 0 || was2 < h->cs_gone_start))
            h->cs_gone_start = was2;
    }
    if (held) {
        /* A burst is arriving, and another station's preamble can begin inside it: carrier
         * sense must see that one too (a lost burst is often lost because of it).  Look at
         * the samples that came since the last look, past the latest preamble known (so a
         * held burst's own preamble is not found again), and hold what is found in a slot of
         * its own: a phantom later in the same payload must not push a real burst out.
         * carrier_scan_abs keeps up, so the holds ending do not re-read what was looked at
         * and re-accept the expired burst's own preamble. */
        long from_abs = h->carrier_scan_abs - CS_OVERLAP_SYMB * h->Nr;
        /* The P + 1 symbols after the latest held carrier are skipped (its own preamble is
         * not found again).  If that carrier is a phantom, released at its first full-window
         * look (its verdict is held once), another station's burst that began in that stretch
         * is still found: carrier_scan_abs keeps P + 2 symbols of lookback behind the
         * window's end (here and in the unheld look), so the look after the release reads the
         * stretch again.  With that lookback taken out of both,
         * test_mfsk_modem_senses_a_burst_just_after_a_released_phantom fails (#802 review,
         * comment 3); taken out of this one alone, it does not.
         * A phantom that passes its re-check is another matter: the P + 1 symbols after it
         * stay skipped for its whole hold, and a burst that begins there is never hit on its
         * own.  Only the phantom's own hold covers it -- sync stays up over the burst, but for
         * its last P + 1 symbols or so.  Accepted. */
        long min_from = latest + (long)(h->P + 1) * h->Nr;
        if (from_abs < min_from) from_abs = min_from;
        if (from_abs < h->b_abs) from_abs = h->b_abs;
        int best = mfsk_cs_find(h, &from_abs);
        if (best >= 0)
            mfsk_cs_add(h, from_abs + best);
        h->carrier_scan_abs = end_abs - (long)(h->P + 2) * h->Nr;
        return 1;
    }
    /* From where the last look stopped, one symbol back so a preamble that
     * straddled it is seen whole; never below the resident-payload range. */
    int resident_end = search_len - h->P * h->Nr;   /* the search above ends here */
    long from_abs = h->b_abs + (resident_end > 0 ? resident_end : 0);
    if (h->carrier_scan_abs - CS_OVERLAP_SYMB * h->Nr > from_abs)
        from_abs = h->carrier_scan_abs - CS_OVERLAP_SYMB * h->Nr;
    int best = mfsk_cs_find(h, &from_abs);
    /* Positions within P symbols of the end cannot be tested yet.  Only forward: after a
     * decode carrier_scan_abs sits past the decoded burst's end (mfsk_rx_consume). */
    if (end_abs - (long)(h->P + 2) * h->Nr > h->carrier_scan_abs)
        h->carrier_scan_abs = end_abs - (long)(h->P + 2) * h->Nr;
    if (best < 0) return 0;
    h->carrier_abs = from_abs + best;
    h->carrier_judged = false;
    mfsk_cs_hit(h, h->carrier_abs);
    return h->carrier_abs + burst > end_abs;
}

/* Empty the receive window and forget every burst found in it.  After a
 * decode the burst is consumed; at a scan hop (unsync) what the window holds
 * was heard on the channel the host has left.  The sample counters run on, so
 * the carrier phase stays tied to the sample. */
static void mfsk_rx_window_clear(mfsk_modem_t *h)
{
    mfsk_cs_forget(h);
    h->pre_scan_abs = h->pst_scan_abs = -1;
    h->n_abs += h->rxlen;
    h->b_abs = h->n_abs / h->dec;           /* rxlen is whole chunks: a multiple of dec */
    h->rxlen = h->bb_len = h->bf_len = h->bf8_len = h->bf8_lo = 0;
    h->anchor_abs = -1;
    h->tried_abs  = -1;
    h->reject_abs = -1;                     /* next burst searches from the top */
    h->pre_fail_abs = -1;
}

/* Drop the window's oldest `drop` samples (a multiple of dec), keeping the
 * derived buffers aligned with the raw one, so the incremental downmix
 * carries on where it was. */
static void mfsk_rx_drop(mfsk_modem_t *h, int drop)
{
    int bdrop = drop / h->dec;
    memmove(h->rxbuf, h->rxbuf + drop, (size_t)(h->rxlen - drop) * sizeof(int16_t));
    /* Keep the derived buffers aligned with the raw one, or the incremental
     * downmix would recompute the wrong region. */
    if (h->bb_len > drop)
        memmove(h->bb, h->bb + drop, (size_t)(h->bb_len - drop) * sizeof(double complex));
    if (h->bf_len > bdrop)
        memmove(h->bf, h->bf + bdrop, (size_t)(h->bf_len - bdrop) * sizeof(double complex));
    if (h->bf8 != h->bf && h->bf8_len > drop)
        memmove(h->bf8, h->bf8 + drop, (size_t)(h->bf8_len - drop) * sizeof(double complex));
    h->bb_len = (h->bb_len > drop) ? h->bb_len - drop : 0;
    h->bf_len = (h->bf_len > bdrop) ? h->bf_len - bdrop : 0;
    h->bf8_len = h->bf8 == h->bf ? h->bf_len : (h->bf8_len > drop) ? h->bf8_len - drop : 0;
    h->bf8_lo  = (h->bf8_lo > drop) ? h->bf8_lo - drop : 0;
    if (h->bf8_lo > h->bf8_len) h->bf8_lo = h->bf8_len;
    h->n_abs += drop;
    h->b_abs += bdrop;
    h->rxlen -= drop;
}

/* A burst decoded: drop it from the window, and only it.  What came after
 * it stays: the next burst of a train starts P symbols past its payload, at
 * the burst's own clock, and a decode can come well after that -- off the
 * nominal clock the payload is read again once it is in at every ratio
 * searched (mfsk_pay_ready), up to NPAY x MFSK_RATE_MAX later.  Clearing the
 * whole window then threw away the next burst's preamble with it, and that
 * burst failed although it decoded alone (#691: the second of two good
 * frames, from 0.3 % off on MFSK and on MFSK500).  Up to a symbol before the next
 * preamble's place is dropped, so the decoded burst's postamble cannot be
 * taken for a new one. */
static void mfsk_rx_consume(mfsk_modem_t *h, int pay8, int ref)
{
    double st = mfsk_pay_start(h, pay8, ref, h->rate);
    double end = st + ((double)h->NPAY + h->P) * h->Nofdm * h->rate - h->Nofdm;
    int drop = end > 0.0 ? (int)end : 0;
    drop = drop / h->dec * h->dec;
    /* A frame can decode before its postamble is all in.  The rest of it then arrives after
     * the window was cleared, and carrier sense took a match on it for a new burst (MFSK500:
     * sync up to 24 s after a good frame).  So carrier sense starts behind the burst's end,
     * less an eighth of a symbol of slack for the next burst's preamble. */
    long past = h->n_abs / h->dec + (long)((end + h->Nofdm) / h->dec) - h->Nr / 8
              + CS_OVERLAP_SYMB * h->Nr;
    if (drop >= h->rxlen) { mfsk_rx_window_clear(h); h->carrier_scan_abs = past; return; }
    mfsk_rx_drop(h, drop);
    mfsk_cs_forget(h);
    h->pre_scan_abs = h->pst_scan_abs = -1;
    h->anchor_abs = -1;
    h->tried_abs  = -1;
    h->reject_abs = -1;
    h->pre_fail_abs = -1;
    h->carrier_scan_abs = past;
}

static int mfsk_be_rawdata_rx(void *ctx, uint8_t *bytes_out, const int16_t *demod_in)
{
    mfsk_modem_t *h = ctx;
    int chunk = h->Nofdm;   /* == nin */

    /* Append this chunk to the sliding window (drop oldest if over capacity). */
    if (h->rxlen + chunk > h->rxcap)
    {
        int drop = h->rxlen + chunk - h->rxhold;
        /* A whole number of the receiver's samples, so bf keeps its grid. */
        drop = (drop + h->dec - 1) / h->dec * h->dec;
        mfsk_rx_drop(h, drop);
    }
    memcpy(h->rxbuf + h->rxlen, demod_in, (size_t)chunk * sizeof(int16_t));
    h->rxlen += chunk;
    h->since_search += chunk;

    /* Rate-limit the (heavy) downmix+search to a few times per burst. */
    int burst = (h->P + h->NPAY) * h->Nofdm;   /* preamble + data */
    if (h->since_search < 4 * h->Nofdm)
        return 0;
    h->since_search = 0;

    mfsk_downmix(h);

    /* Nothing can decode until a whole burst could be present, but a burst can
     * already be arriving: the window starts empty after every decode and on
     * open, and without this the carrier sense below stayed dark for a burst's
     * length (13 s) -- on air, a station keyed a repeated handover over the
     * peer's floor frame 1.3 s into it. */
    if (h->rxlen < burst)
    {
        h->last_sync = mfsk_carrier_sense(h, h->bf_len - h->NPAY * h->Nr);
        return 0;
    }

    /* Primary sync anchor: the preamble at the burst head.  The payload's NPAY
     * symbols start P symbols after it. */
    /* Only search offsets whose payload could still be resident.  A preamble
     * found beyond bf_len - (P+NPAY)*Nofdm cannot be demodulated yet, so
     * correlating out there is pure cost -- and with a two-burst window that is
     * half the buffer.  Trimming the range keeps the search proportional to
     * what is actually decodable. */
    /* Re-use a preamble we have already located rather than correlating for it
     * again.  The burst does not move: only the window slides under it, and
     * n_abs tracks exactly how far.  Searching afresh every 4 symbols meant
     * re-finding the same peak six times a second over a multi-second window,
     * which is most of this decoder's CPU -- and CPU is what decides whether it
     * keeps up on a lossy real-time capture (ALSA drops on overrun; the FIFO
     * path, which blocks instead, decodes the same burst fine) and whether it
     * runs at all on a 32-bit Pi. */
    double metric = 0.0;
    int off = -1;
    int search_len = h->bf_len - h->NPAY * h->Nr;

    if (h->anchor_abs >= 0)
    {
        long rel = h->anchor_abs - h->b_abs;
        if (rel >= 0 && rel <= (long)search_len)
        {
            off = (int)rel;          /* still in view: no correlation needed */
            metric = 1.0;
        }
        else
        {
            h->anchor_abs = -1;      /* slid out of the window */
        }
    }

    if (off < 0 && search_len > h->P * h->Nr)
    {
        /* Resume past a peak we already proved wrong.  The search returns the
         * EARLIEST offset above threshold, so a rejected peak at X means there
         * is nothing above threshold before X -- restarting after it skips no
         * real burst (but for one starting less than a symbol behind X, the
         * same peak in practice), and without this a single false peak is re-found
         * and re-rejected forever while the true preamble sits behind it.
         * Two symbols past it, not one: the search refines its candidate by up
         * to a symbol either way (mfsk_sync_search), and from one symbol past a
         * real preamble that failed it refined back onto it, every look.  The
         * check below then threw it away, nothing was searched beyond it, and
         * the next burst of a train, P symbols past that one's postamble, never
         * decoded, although it did alone (#691: on MFSK500 at the nominal
         * clock, on the floor from 0.05 % slow). */
        int start_symb = 0;
        if (h->reject_abs >= 0)
        {
            long rel = h->reject_abs - h->b_abs;
            if (rel < 0) h->reject_abs = -1;                 /* slid out */
            else start_symb = (int)(rel / h->Nr) + 2;
        }
        /* Nor search again what an earlier look already found empty: the
         * window only grows at its end, and a correlation reads only the
         * samples under it, so an offset that held no preamble then holds
         * none now.  Searching the whole window every four symbols, on a
         * listening station that hears only noise, was most of its CPU.
         * SCAN_OVERLAP_SYMB back covers the refinement's reach and the
         * downmix filter's still-settling tail. */
        if (h->pre_scan_abs >= 0)
        {
            long rel = h->pre_scan_abs - h->b_abs - (long)SCAN_OVERLAP_SYMB * h->Nr;
            int s = rel > 0 ? (int)(rel / h->Nr) : 0;
            if (s > start_symb) start_symb = s;
        }
        /* Sweep frequency hypotheses, not just time. Without this a dial
         * error of half a subcarrier makes the preamble invisible, and no
         * amount of time searching recovers it.
         *
         * Take the BEST hypothesis, not the first one over the threshold. At
         * half-bin spacing a neighbouring hypothesis is only 0.5 bin off and
         * still correlates well enough to pass the gate, so first-past-the-post
         * latches the wrong offset and the payload de-rotation is then half a
         * bin out -- acquisition "succeeds" and every frame fails CRC. (Whole-
         * bin spacing hid this: neighbours were a full bin away and fell below
         * the gate.)
         *
         * A confirmed lock short-circuits the sweep to a single correlation,
         * because the offset belongs to the radio pair and does not wander
         * mid-session. The lock is dropped again whenever a resident payload
         * fails CRC, so a wrong latch cannot wedge the decoder. */
        if (h->freq_locked)
        {
            int hy = h->freq_hb - h->hyp_lo;
            if (hy >= 0 && hy < h->nhyp)
                off = mfsk_sync_search(h->bf, search_len, 1, h->preT_hyp[hy],
                                       h->preE, h->preN, h->Nr, start_symb,
                                       &metric);
            if (off < 0) h->freq_locked = 0;   /* stale lock: re-sweep below */
        }

        if (off < 0)
        {
            double best_metric = -1.0;
            int    best_off = -1, best_hb = h->freq_hb;
            for (int hy = 0; hy < h->nhyp; hy++)
            {
                double m = 0.0;
                int o = mfsk_sync_search(h->bf, search_len, 1, h->preT_hyp[hy],
                                         h->preE, h->preN, h->Nr,
                                         start_symb, &m);
                if (o >= 0 && m > best_metric)
                {
                    best_metric = m;
                    best_off    = o;
                    best_hb     = h->hyp_lo + hy;
                }
            }
            if (best_off >= 0)
            {
                off        = best_off;
                metric     = best_metric;
                h->freq_hb = best_hb;
            }
        }

        /* The search refines its candidate to sub-symbol precision, and can
         * refine it back onto the peak it was told to start past: a rejected
         * anchor must never be taken again, or it is tried once and then
         * sits there as "already tried" while the burst behind it goes by. */
        bool none_found = off < 0;   /* every hypothesis searched to the end */
        if (off >= 0 && h->reject_abs >= 0 && h->b_abs + (long)off <= h->reject_abs)
            off = -1;
        if (off >= 0)
            h->anchor_abs = h->b_abs + (long)off;
        else if (none_found)   /* every offset with a whole preamble in view */
            h->pre_scan_abs = h->b_abs + (long)(search_len / h->Nr - h->P) * h->Nr;
    }
    int payoff = (off >= 0) ? off + h->P * h->Nr : -1;
    /* ...and at the full rate, where the payload is read (bf8). */
    int payoff8 = payoff >= 0 ? payoff * h->dec : -1;
    /* the clock search moves the start by up to NPAY symbols times
     * MFSK_RATE_MAX, a gap's read by two symbols */
    int reach8 = (int)(h->NPAY * h->Nofdm * MFSK_RATE_MAX) + (MFSK_SLIP_MAX_SYMB + 1) * h->Nofdm;
    if (payoff8 >= 0)
        mfsk_full_rate(h, payoff8 - reach8);
    /* Decode a given burst ONCE.  Once the anchor is fixed and the payload is
     * fully resident, the samples feeding the demod no longer change, so
     * re-running a 50-iteration LDPC decode every 4 symbols cannot produce a
     * different answer -- it just burns CPU in bursts, and a spike is exactly
     * what makes a real-time capture overrun and lose the NEXT burst.  (The
     * FIFO path blocks instead of dropping, which is why it completes transfers
     * while ALSA and PulseAudio both stall after one frame.)  "Resident"
     * means in at the slowest sample clock searched, which is when
     * mfsk_try_payload has tried everything it will. */
    int payload_resident = (payoff8 >= 0) && mfsk_pay_ready(h, payoff8, h->P);
    int already_tried = (h->anchor_abs >= 0) && (h->tried_abs == h->anchor_abs);
    int nbytes = 0;
    int dec_pay8 = payoff8, dec_ref = h->P;   /* the anchor that decoded */
    if (payoff >= 0 && !already_tried)
    {
        nbytes = mfsk_try_payload(h, payoff8, h->P, -1, bytes_out, true);
        if ((payload_resident || nbytes > 0) && h->anchor_abs >= 0)
        {
            if (nbytes > 0)
            {
                h->tried_abs = h->anchor_abs;  /* settled: do not redo this burst */
                h->freq_locked = 1;            /* a CRC pass confirms the offset */
            }
            else
            {
                /* Could be a false peak, or a right peak at the wrong offset.
                 * Drop the frequency lock either way so the next search
                 * re-argmaxes instead of trusting a hypothesis that has just
                 * produced an undecodable frame. */
                h->freq_locked = 0;
                /* A fully-resident payload that fails CRC is either a false
                 * peak or an undecodable burst.  Either way this anchor has
                 * nothing left to give: release it and let the search move on,
                 * rather than caching it and going blind until it slides out. */
                if (h->anchor_abs > h->reject_abs) h->reject_abs = h->anchor_abs;
                h->tried_abs  = h->anchor_abs;
                h->anchor_abs = -1;
                h->pre_fail_abs = h->n_abs + (long)payoff8;   /* for its postamble */
            }
        }
    }

    /* Fallback anchor: the postamble at the burst tail.  On a half-duplex HF
     * link the HEAD of a burst is the fragile part — the far end may still be
     * keyed, releasing PTT, or the local AGC/turnaround is still settling — so a
     * clipped preamble is common (seen directly over the -x sock virtual clock:
     * the ISS starts data while the IRS is finishing its connect turnaround, and
     * the ~13.5 s MFSK burst is then lost to a full ACK-timeout retransmit).
     * The postamble is the same P known symbols emitted after the data, so it
     * anchors the payload just as well: the NPAY data symbols immediately
     * PRECEDE it.  Only used when the preamble path did not already decode. */
    /* Only worth the second correlation when the preamble anchor genuinely had
     * nothing to offer: either it found no preamble at all, or it found one
     * whose payload was present and still failed.  While the burst is merely
     * incomplete there is nothing for this to recover, and running it on every
     * such attempt doubled the search cost for no chance of a frame. */
    int payload_was_resident = payload_resident;
    if (nbytes <= 0 && (off < 0 || payload_was_resident))
    {
        double pmetric = 0.0;
        int pstart = 0;
        if (h->pst_scan_abs >= 0)
        {
            long rel = h->pst_scan_abs - h->b_abs - (long)SCAN_OVERLAP_SYMB * h->Nr;
            pstart = rel > 0 ? (int)(rel / h->Nr) : 0;
        }
        int poff = mfsk_sync_search(h->bf, h->bf_len, 1, h->pstT, h->pstE,
                                    h->pstN, h->Nr, pstart, &pmetric);
        /* The search refines its candidate and can land back on a postamble
         * it was told to start past, as the preamble's can (above), and a
         * payload is tried once: re-reading a failed one every 4 symbols,
         * sample-clock search and all, would be most of the decoder's CPU. */
        if (poff >= 0 && h->b_abs + (long)poff <= h->pst_tried_abs)
        {
            h->pst_scan_abs = h->b_abs + (long)poff + (long)(SCAN_OVERLAP_SYMB + 1) * h->Nr;
        }
        else if (poff >= 0)
        {
            int ppayoff8 = (poff - h->NPAY * h->Nr) * h->dec;
            long pre = h->pre_fail_abs - h->n_abs;   /* that burst's preamble, if it failed */
            mfsk_full_rate(h, (pre >= 0 && pre < ppayoff8 ? (int)pre : ppayoff8) - reach8);
            int pn = mfsk_try_payload(h, ppayoff8, -h->NPAY, pre >= 0 ? (int)pre : -1, bytes_out, true);
            h->pst_tried_abs = h->b_abs + (long)poff;
            if (pn > 0)
            {
                off = poff;
                nbytes = pn;
                dec_pay8 = ppayoff8;
                dec_ref = -h->NPAY;
            }
            else   /* its payload failed, or is not in view: it will not change */
                h->pst_scan_abs = h->b_abs + (long)poff + (long)(SCAN_OVERLAP_SYMB + 1) * h->Nr;
        }
        else
            h->pst_scan_abs = h->b_abs + (long)(h->bf_len / h->Nr - h->P) * h->Nr;

        if (nbytes <= 0 && off < 0 && h->anchor_abs < 0 && h->pst_span)
        {
            nbytes = mfsk_shifted_tail(h, reach8, &dec_pay8, bytes_out);
            if (nbytes > 0) dec_ref = -h->NPAY;
        }
    }

    /* Sync means "a burst is arriving": its preamble located, its payload not
     * all in yet.  The ARQ reads it as the peer being on the air.  It used to
     * stay set from a decode until the window refilled -- the early return
     * above leaves it untouched, and that is ~13 s after a burst had ended --
     * so the carousel's receiver deferred its answer to a round until the
     * sender, hearing nothing, had keyed the next one. */
    int arriving = off >= 0 && off + (h->P + h->NPAY) * h->Nr > h->bf_len;
    if (nbytes <= 0 && !arriving)
        arriving = mfsk_carrier_sense(h, search_len);
    h->last_sync = nbytes <= 0 && arriving;
    if (nbytes <= 0)
        return 0;
    mfsk_rx_consume(h, dec_pay8, dec_ref);  /* burst consumed */
    return nbytes;
}

static float mfsk_be_rx_fade_db(void *ctx)
{
    return ((mfsk_modem_t *)ctx)->last_fade;
}

static void mfsk_be_get_stats(void *ctx, int *sync, float *snr)
{
    mfsk_modem_t *h = ctx;
    if (sync) *sync = h->last_sync;
    if (snr)  *snr  = h->last_snr;
}

static int mfsk_be_get_rx_status(void *ctx) { (void)ctx; return 0; }

static int mfsk_be_get_freq_offset(void *ctx, float *hz)
{
    mfsk_modem_t *h = ctx;
    if (!h->foff_valid) return 0;
    *hz = h->foff_hz;
    return 1;
}

/* ======================================================================
 * Pattern ACK (Welch-Costas tone burst) — TX and detect
 *
 * A pattern ACK is a short tone burst (ack_tones = plain ACK, break_tones =
 * ACK+TURN) at the MFSK geometry.  No preamble, no LDPC: the detector slides a
 * non-coherent matched filter over the baseband and counts matched symbols.
 * These helpers own a lazily-initialised (mfsk_t, ofdm_frame_t) at the same
 * geometry as the MFSK backend so the datalink layer can emit/detect patterns
 * without holding a full mfsk_modem_t.
 * ====================================================================== */

/* One geometry per MFSK mode, built once, and the one in use: a session's
 * floor (mfsk_pattern_set_geometry) can change while the RX thread runs its
 * detector, so each call reads the selection once and works on that. */
typedef struct {
    mfsk_t       m;
    ofdm_frame_t o;
    double       lpf[MFSK_LPF_TAPS];
    int          nofdm;
    int          fcg;      /* carrier table, as mfsk_modem_t.fcg */
} pat_geom_t;
static const int      g_pat_modes[] = { MERCURY_MODE_MFSK, MERCURY_MODE_MFSK_N16, MERCURY_MODE_MFSK_N32 };
#define PAT_NGEOM ((int)(sizeof(g_pat_modes) / sizeof(g_pat_modes[0])))
static pat_geom_t     g_pat_geoms[PAT_NGEOM];
static pthread_once_t g_pat_once = PTHREAD_ONCE_INIT;
static _Atomic int    g_pat_sel = 0;
/* The ACK and BREAK lists in use: the session's while a carousel session
 * seeds the modem (mfsk_pattern_set_session), the global ones otherwise. */
static pthread_mutex_t g_pat_lists_mtx = PTHREAD_MUTEX_INITIALIZER;
static int          g_pat_ack[MFSK_MAX_ACK_TONES], g_pat_brk[MFSK_MAX_ACK_TONES];
static bool         g_pat_lists_set = false;
static _Atomic unsigned g_pat_gen = 1;     /* bumped on every change */

static void pat_geoms_init(void)
{
    pthread_once(&g_fc_once, fc_table_init);
    for (int i = 0; i < PAT_NGEOM; i++)
    {
        pat_geom_t *g = &g_pat_geoms[i];
        int mode = g_pat_modes[i];
        int nfft = mode == MERCURY_MODE_MFSK_N32 ? 2 * MFSK_NFFT : MFSK_NFFT;
        mfsk_init(&g->m, mode == MERCURY_MODE_MFSK_N16 ? 16 : MFSK_M, MFSK_NCAR, 1);
        ofdm_frame_init(&g->o, nfft, MFSK_NCAR, MFSK_GI, 0);
        g->nofdm = ofdm_frame_nofdm(&g->o);
        g->fcg = nfft == MFSK_NFFT ? 0 : 1;
        mklpf(g->lpf, MFSK_LPF_FC);
    }
}

static const pat_geom_t *pat_geom(void)
{
    pthread_once(&g_pat_once, pat_geoms_init);
    return &g_pat_geoms[atomic_load(&g_pat_sel)];
}

void mfsk_pattern_set_geometry(int mode)
{
    pthread_once(&g_pat_once, pat_geoms_init);
    mode = mercury_mode_mfsk_geom(mode);   /* a short connect frame's: its floor's */
    int i = 0;
    while (i < PAT_NGEOM && g_pat_modes[i] != mode) i++;
    if (i == PAT_NGEOM || i == atomic_load(&g_pat_sel))
        return;
    pthread_mutex_lock(&g_pat_lists_mtx);
    atomic_store(&g_pat_sel, i);
    g_pat_lists_set = false;            /* back to this geometry's global lists */
    pthread_mutex_unlock(&g_pat_lists_mtx);
    atomic_fetch_add(&g_pat_gen, 1);
}

int mfsk_pattern_geometry(void) { pat_geom(); return g_pat_modes[atomic_load(&g_pat_sel)]; }

static void pat_lists(const pat_geom_t *G, int *ack, int *brk)
{
    pthread_mutex_lock(&g_pat_lists_mtx);
    if (!g_pat_lists_set) {
        memcpy(g_pat_ack, G->m.ack_tones, sizeof(g_pat_ack));
        memcpy(g_pat_brk, G->m.break_tones, sizeof(g_pat_brk));
        g_pat_lists_set = true;
    }
    memcpy(ack, g_pat_ack, sizeof(g_pat_ack));
    memcpy(brk, g_pat_brk, sizeof(g_pat_brk));
    pthread_mutex_unlock(&g_pat_lists_mtx);
}

void mfsk_pattern_set_lists(const int *ack, const int *brk)
{
    const pat_geom_t *G = pat_geom();
    pthread_mutex_lock(&g_pat_lists_mtx);
    memcpy(g_pat_ack, ack ? ack : G->m.ack_tones, sizeof(g_pat_ack));
    memcpy(g_pat_brk, brk ? brk : G->m.break_tones, sizeof(g_pat_brk));
    g_pat_lists_set = true;
    pthread_mutex_unlock(&g_pat_lists_mtx);
    atomic_fetch_add(&g_pat_gen, 1);
}

bool mfsk_pattern_set_session(uint32_t key)
{
    const pat_geom_t *G = pat_geom();
    int ack[MFSK_MAX_ACK_TONES] = {0}, brk[MFSK_MAX_ACK_TONES] = {0};
    bool bound = mfsk_session_patterns(&G->m, key, NULL, 0, ack, brk);
    pthread_mutex_lock(&g_pat_lists_mtx);
    memcpy(g_pat_ack, ack, sizeof(g_pat_ack));
    memcpy(g_pat_brk, brk, sizeof(g_pat_brk));
    g_pat_lists_set = true;
    pthread_mutex_unlock(&g_pat_lists_mtx);
    atomic_fetch_add(&g_pat_gen, 1);
    return bound;
}

static _Atomic float g_pat_rx_offset_hz = 0.0f;

void mfsk_pattern_set_rx_offset(float hz)
{
    if (!isfinite(hz)) hz = 0.0f;
    atomic_store(&g_pat_rx_offset_hz, hz);
}

float mfsk_pattern_rx_offset(void) { return atomic_load(&g_pat_rx_offset_hz); }

int mfsk_pattern_nsymb(void)
{
    const pat_geom_t *G = pat_geom();
    return G->m.ack_pattern_nsymb;
}

int mfsk_pattern_max_tx_samples(void)
{
    const pat_geom_t *G = pat_geom();
    return G->m.ack_pattern_nsymb * G->nofdm;
}

/* Generate the ack/break pattern as int16 passband.  Returns sample count. */
int mfsk_pattern_tx(int16_t *out, int pattern_kind)
{
    const pat_geom_t *G = pat_geom();
    int ns = G->m.ack_pattern_nsymb;

    mfsk_cplx *bins = (mfsk_cplx *)calloc((size_t)ns * MFSK_NCAR, sizeof(mfsk_cplx));
    if (!bins) return 0;
    mfsk_t m = G->m;      /* with the lists in use */
    pat_lists(G, m.ack_tones, m.break_tones);
    if (pattern_kind == 1)   /* ARQ_PATTERN_BREAK */
        mfsk_generate_break_pattern(&m, bins);
    else
        mfsk_generate_ack_pattern(&m, bins);

    long tx_n = 0;
    double complex tail[MFSK_XFADE];
    int have_tail = 0;
    int written = mfsk_synth(&G->o, G->fcg, G->nofdm, bins, ns, out, &tx_n, tail, &have_tail, 1);
    free(bins);
    return written;
}

int mfsk_nav_tx(int16_t *out, int cls)
{
    const pat_geom_t *G = pat_geom();
    if (cls < 0) cls = 0;
    if (cls >= MFSK_NAV_CLASSES) cls = MFSK_NAV_CLASSES - 1;
    int ns = G->m.ack_pattern_nsymb;
    mfsk_cplx *bins = (mfsk_cplx *)calloc((size_t)ns * MFSK_NCAR, sizeof(mfsk_cplx));
    if (!bins) return 0;
    mfsk_t m = G->m;
    memcpy(m.ack_tones, mfsk_nav_tones[cls], sizeof(mfsk_nav_tones[cls]));
    mfsk_generate_ack_pattern(&m, bins);
    long tx_n = 0;
    double complex tail[MFSK_XFADE];
    int have_tail = 0;
    int written = mfsk_synth(&G->o, G->fcg, G->nofdm, bins, ns, out, &tx_n, tail, &have_tail, 1);
    free(bins);
    return written;
}

/* Detect a pattern ACK in an int16 passband chunk.  Returns 1 on a match and
 * sets *is_break (1 = ACK+TURN break, 0 = plain ACK); 0 if none. */
int mfsk_pattern_detect(const int16_t *pb, int n, int *is_break)
{
    const pat_geom_t *G = pat_geom();
    if (!pb || n < G->m.ack_pattern_nsymb * G->nofdm)
        return 0;

    /* Downmix passband -> complex baseband + LPF (same as mfsk_downmix). */
    double complex *bb = (double complex *)malloc((size_t)n * sizeof(double complex));
    double complex *bf = (double complex *)malloc((size_t)n * sizeof(double complex));
    if (!bb || !bf) { free(bb); free(bf); return 0; }
    for (int i = 0; i < n; i++)
    {
        double x = (double)pb[i];
        bb[i] = 2.0 * x * fc_phasor_g(G->fcg, i);
    }
    for (int i = 0; i < n; i++)
    {
        double complex a = 0;
        for (int k = 0; k < MFSK_LPF_TAPS; k++)
        {
            int j = i - k + MFSK_LPF_TAPS / 2;
            if (j >= 0 && j < n) a += G->lpf[k] * bb[j];
        }
        bf[i] = a;
    }

    /* Score ack and break in ONE pass.  These two calls used to redo every
     * FFT over the same samples for the sake of a different tone list, which
     * doubled the cost of the most expensive thing in the RX loop (measured
     * 3.5k samp/s against 8k arriving — the reason arq.c only runs this inside
     * bounded windows). */
    int ns  = G->m.ack_pattern_nsymb;
    int ack[MFSK_MAX_ACK_TONES], brk[MFSK_MAX_ACK_TONES];
    pat_lists(G, ack, brk);
    const int *lists[2] = { ack, brk };
    int scores[2] = {0, 0};
    mfsk_detect_patterns(&G->m, &G->o, bf, n, lists, 2,
                         G->m.ack_pattern_len, ns, scores, NULL);
    int ack_score = scores[0];
    int brk_score = scores[1];
    free(bb); free(bf);

    bool ack_hit = ack_score >= G->m.ack_match_threshold;
    bool brk_hit = brk_score >= G->m.break_match_threshold;
    if (!ack_hit && !brk_hit)
        return 0;
    /* Prefer the higher-scoring symbol so the two are told apart cleanly. */
    if (brk_hit && (!ack_hit || brk_score >= ack_score))
    {
        if (is_break) *is_break = 1;
        return 1;
    }
    if (is_break) *is_break = 0;
    return 1;
}

static void mfsk_be_set_crc_seed(void *ctx, uint16_t seed, int accept_plain)
{
    mfsk_modem_t *h = ctx;
    h->crc_seed = seed;
    h->crc_accept_plain = accept_plain;
}

static int mfsk_be_rx_crc_seeded(void *ctx)
{
    return ((mfsk_modem_t *)ctx)->rx_seeded;
}

static void mfsk_be_harq_reset(void *ctx)
{
    mfsk_modem_t *h = (mfsk_modem_t *)ctx;
    if (!h || !h->llr_acc || !h->code) return;
    memset(h->llr_acc, 0, (size_t)h->code->N * sizeof(float));
    h->harq_copies = 0;
    h->harq_first_ms = 0;
}

/* Drop what the receiver holds of a frame, as freedv's UNSYNC does.  The
 * window keeps up to two bursts of audio, so emptying the ring in front of it
 * (modem.c, at a scan hop) left a CALL cut off by the hop in here, and audio
 * from the next channel completed it: on air (KG9NI, 1.9.24, 2026-11-16) an
 * MFSK CALL decoded 1.1 s after the scanner came back to its channel, 30 s
 * after it was sent, and was answered after the caller had given up. */
static void mfsk_be_unsync(void *ctx)
{
    mfsk_modem_t *h = (mfsk_modem_t *)ctx;
    if (!h) return;
    mfsk_rx_window_clear(h);
    h->since_search = 0;
    h->last_sync = 0;
    mfsk_be_harq_reset(ctx);
}

static void mfsk_be_set_harq(void *ctx, int enabled)
{
    mfsk_modem_t *h = (mfsk_modem_t *)ctx;
    if (!h) return;
    h->harq_on = enabled ? 1 : 0;
    if (!enabled) mfsk_be_harq_reset(ctx);
}

const modem_backend_t modem_backend_mfsk = {
    .name             = "mfsk",
    .open             = mfsk_be_open,
    .close            = mfsk_be_close,
    .configure        = mfsk_be_configure,
    .bits_per_frame   = mfsk_be_bits_per_frame,
    .n_tx_samples     = mfsk_be_n_tx_samples,
    .n_max_rx_samples = mfsk_be_n_max_rx_samples,
    .n_nom_samples    = mfsk_be_n_nom_samples,
    .sample_rate      = mfsk_be_sample_rate,
    .bandwidth_hz     = mfsk_be_bandwidth_hz,
    .get_mode         = mfsk_be_get_mode,
    .frames_per_burst = mfsk_be_frames_per_burst,
    .preamble_tx      = mfsk_be_preamble_tx,
    .rawdata_tx       = mfsk_be_rawdata_tx,
    .postamble_tx     = mfsk_be_postamble_tx,
    .nin              = mfsk_be_nin,
    .rawdata_rx       = mfsk_be_rawdata_rx,
    .get_stats        = mfsk_be_get_stats,
    .rx_fade_db       = mfsk_be_rx_fade_db,
    .get_rx_status    = mfsk_be_get_rx_status,
    .harq_reset       = mfsk_be_harq_reset,
    .set_harq         = mfsk_be_set_harq,
    .unsync           = mfsk_be_unsync,
    .set_crc_seed     = mfsk_be_set_crc_seed,
    .rx_crc_seeded    = mfsk_be_rx_crc_seeded,
    .get_freq_offset  = mfsk_be_get_freq_offset,
};


/* ----------------------------------------------------------------------
 * Sliding detection window -- see modem_mfsk.h for why it paces.
 * ---------------------------------------------------------------------- */
/* How long an event waits for a stronger overlapping one: two symbols. */
#define PAT_HOLD(G) (2 * (G)->nofdm)

int mfsk_pattern_window_events(mfsk_pattern_window_t *w, const int16_t *pcm, int n,
                               mfsk_pattern_ev_t *out, int maxev)
{
    if (!w || !pcm || n <= 0)
        return 0;
    const pat_geom_t *G = pat_geom();
    if (w->det && w->geom != G)
    {
        /* the session's floor changed the geometry: start over at the new one */
        mfsk_pattern_window_free(w);
    }
    if (!w->det)
    {
        w->geom = G;
        w->det = mfsk_stream_det_new(&G->m, &G->o, G->m.ack_pattern_len,
                                     G->m.ack_pattern_nsymb);
        if (!w->det)
            return 0;             /* no memory, no detection; never a crash */
        /* A NAV threshold a symbol above the ACK's: a session ACK or BREAK
         * at a few dB can cross-read as a NAV class at the ACK's threshold
         * (a window straddling two of its symbols matches either tone),
         * aligned a few symbols early, before the pattern itself is
         * complete -- and a false NAV is a hold of up to 32 s.  At 9 of 16
         * (pattern_probe): 0 cross-reads in 2048 clean session ACK/BREAK
         * bursts (3 at 8), 0 false headers in 10 h of noise (4 at 8), for
         * about 0.7 dB at -14 dB; 98 % detection at -12 dB still. */
        int nav_thr = G->m.ack_match_threshold + 1;
        for (int k = 0; k < MFSK_NAV_CLASSES; k++)
            mfsk_stream_det_set_list(w->det, MFSK_PAT_NAV(k), mfsk_nav_tones[k], nav_thr);
        w->gen = 0;
    }
    unsigned gen = atomic_load(&g_pat_gen);
    if (w->gen != gen)
    {
        /* the session's lists changed (a session began or ended): what is in
         * the ring was scored against the old ones */
        int ack[MFSK_MAX_ACK_TONES], brk[MFSK_MAX_ACK_TONES];
        pat_lists(G, ack, brk);
        mfsk_stream_det_set_list(w->det, MFSK_PAT_ACK, ack, G->m.ack_match_threshold);
        mfsk_stream_det_set_list(w->det, MFSK_PAT_BREAK, brk, G->m.break_match_threshold);
        mfsk_stream_det_reset(w->det);
        w->gen = gen;
    }

    /* The peer off frequency: rotate its baseband back by its offset.  The
     * downmix mirrors the spectrum (MFSK_FC), so a burst df above nominal
     * sits at -df here and comes back by e^(+j 2 pi df t).  The detector is
     * non-coherent, so a new offset may start the rotation at any phase. */
    float off = atomic_load(&g_pat_rx_offset_hz);
    if (off != w->rot_hz || (off != 0.0f && w->rot_re == 0.0 && w->rot_im == 0.0))
    {
        double ph = 2.0 * M_PI * (double)off / MFSK_FS;
        w->rot_hz = off;
        w->rot_re = 1.0; w->rot_im = 0.0;
        w->rot_dre = cos(ph); w->rot_dim = sin(ph);
    }
    bool rotate = off != 0.0f;

    /* Downmix and low-pass, one sample at a time: the filter
     * mfsk_pattern_detect() applies to a whole buffer, causal here, so the
     * stream runs MFSK_LPF_TAPS/2 samples late. */
    int nout = 0;
    for (int i = 0; i < n; i++)
    {
        double complex x = 2.0 * (double)pcm[i] * fc_phasor_g(G->fcg, w->n++);
        if (rotate)
        {
            x *= w->rot_re + I * w->rot_im;
            double re = w->rot_re * w->rot_dre - w->rot_im * w->rot_dim;
            double im = w->rot_re * w->rot_dim + w->rot_im * w->rot_dre;
            w->rot_re = re; w->rot_im = im;
        }
        w->hist_re[w->hist_pos] = creal(x);
        w->hist_im[w->hist_pos] = cimag(x);
        double ar = 0.0, ai = 0.0;
        int h = w->hist_pos;
        for (int k = 0; k < MFSK_LPF_TAPS; k++)
        {
            ar += G->lpf[k] * w->hist_re[h];
            ai += G->lpf[k] * w->hist_im[h];
            h = h ? h - 1 : MFSK_LPF_TAPS - 1;
        }
        w->hist_pos = (w->hist_pos + 1) % MFSK_LPF_TAPS;
        double complex y = ar + I * ai;
        mfsk_stream_event_t ev[4];
        int nev = mfsk_stream_det_push(w->det, &y, 1, ev, 4);
        for (int e = 0; e < nev; e++)
        {
            /* Overlapping events: one burst read as more than one list.  The
             * strongest stands; a weaker one never reaches the caller. */
            long long st = ev[e].pos - MFSK_LPF_TAPS / 2, span = (long long)G->m.ack_pattern_nsymb * G->nofdm;
            if (w->last_score && llabs(st - w->last_start) < span && ev[e].score <= w->last_score)
                continue;
            bool drop = false;
            for (int q = 0; q < w->npend; q++)
            {
                if (llabs(st - w->pend[q].start) >= span) continue;
                if (ev[e].score <= w->pend[q].score) { drop = true; break; }
                w->pend[q] = w->pend[--w->npend];     /* the newcomer is stronger */
                q--;
            }
            if (drop || w->npend >= (int)(sizeof w->pend / sizeof w->pend[0]))
                continue;
            w->pend[w->npend].kind  = ev[e].list;
            w->pend[w->npend].start = st;
            w->pend[w->npend].score = ev[e].score;
            w->pend_due[w->npend]   = w->n + PAT_HOLD(G);
            w->npend++;
        }
        for (int q = 0; q < w->npend && nout < maxev; q++)
        {
            if (w->pend_due[q] > w->n) continue;
            out[nout++] = w->pend[q];
            w->last_start = w->pend[q].start;
            w->last_score = w->pend[q].score;
            w->pend[q] = w->pend[w->npend - 1];
            w->pend_due[q] = w->pend_due[w->npend - 1];
            w->npend--;
            q--;
        }
    }
    if (rotate)
    {
        double mag = sqrt(w->rot_re * w->rot_re + w->rot_im * w->rot_im);   /* rounding drift */
        if (mag > 0.0) { w->rot_re /= mag; w->rot_im /= mag; }
    }
    return nout;
}

long long mfsk_pattern_window_samples(const mfsk_pattern_window_t *w) { return w ? w->n : 0; }

int mfsk_pattern_window_push(mfsk_pattern_window_t *w, const int16_t *pcm, int n,
                             int *is_break)
{
    mfsk_pattern_ev_t ev[16];
    int nev = mfsk_pattern_window_events(w, pcm, n, ev, 16);
    int hit = 0, best = -1, brk = 0;
    for (int e = 0; e < nev; e++)
    {
        if (ev[e].kind != MFSK_PAT_ACK && ev[e].kind != MFSK_PAT_BREAK) continue;
        /* the higher score wins, as in mfsk_pattern_detect() */
        if (ev[e].score > best) { best = ev[e].score; brk = ev[e].kind == MFSK_PAT_BREAK; }
        hit = 1;
    }
    if (hit && is_break) *is_break = brk;
    return hit;
}

void mfsk_pattern_window_reset(mfsk_pattern_window_t *w)
{
    if (!w) return;
    if (w->det) mfsk_stream_det_reset(w->det);
    memset(w->hist_re, 0, sizeof(w->hist_re));
    memset(w->hist_im, 0, sizeof(w->hist_im));
    w->npend = 0;
    w->last_start = 0;
    w->last_score = 0;
    w->hist_pos = 0;
    w->n = 0;
}

void mfsk_pattern_window_free(mfsk_pattern_window_t *w)
{
    if (!w) return;
    mfsk_stream_det_free(w->det);
    memset(w, 0, sizeof(*w));
}
