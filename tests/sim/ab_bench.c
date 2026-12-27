/* Deterministic ARQ throughput/integrity bench over a channel matrix.
 *
 *   ab_bench <seed> <channel> [bidir]
 *   channel := clean | awgn:<per> | cliff:<snr_db> | nvis | fade:<snr_db>:<doppler_hz>
 * AB_LIMIT_MIN=<minutes> raises the bidir run's 30-minute virtual limit.
 * AB_GUARD_MS=<ms> sets the channel's delivery guard (default 150): a slower
 * receive path, e.g. +25 ms for the impulse blanker (docs/RX-BLANKER-FINDINGS.md).
 * AB_CONNECT_MS=<ms> raises the connect's 30 s virtual window: at 2 % loss a
 * seed that loses its first CALL connects just past 30 s once the guard is
 * 170 ms or more (seeds 7, 20, 38) and would read as NOCONNECT.
 * SIM_CS=<acq_ms> in the environment turns the sim's carrier sense on (bidir),
 * without which the FSM's listen-before-talk checks are inert.
 * bidir: both stations queue 8 KB at once, on a half-duplex medium, and the
 * virtual time until BOTH transfers complete is printed (done_ms) -- the turn
 * handover is where that is won or lost.
 *
 * Connects two real arq_fsm sessions over the two-FSM sim, applies the named
 * channel to an 8 KB transfer, and prints delivered/total, integrity,
 * final mode and conn_state after 30 virtual minutes.  It links against the
 * arq_fsm.c of whatever tree it is compiled in, so an A/B comparison is:
 *
 *   gcc ... -I<treeA/...> ab_bench.c <sim srcs> <treeA arq_*.c> -o benchA
 *   gcc ... -I<treeB/...> ab_bench.c <sim srcs> <treeB arq_*.c> -o benchB
 *   for ch in clean awgn:0.25 cliff:-5 nvis; do for s in $(seq 1 16); do
 *     benchA $s $ch; benchB $s $ch; done; done   # compare delivered/integrity
 *
 * NB: the sim channel PRNG is a single shared stream, so once the two builds
 * make different mode/timing decisions they consume it differently and see
 * different erasure realizations.  Per-seed A/B is therefore only loosely
 * controlled; trust the AGGREGATE over many seeds, and always the integrity
 * flag (which must be OK on every run).  Used for the S1 fade-cliff merge
 * decision — see docs/S1-FADECLIFF-DECISION.md.
 */
#include "sim_clock.h"
#include "sim_channel.h"
#include "sim_endpoint.h"
#include "sim_core.h"
#include "arq_fsm.h"
#include "arq_protocol.h"
#include "modem_psk.h"             /* MERCURY_MODE_PSK3 */
#include "freedv_api.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>

/* Measured NVIS (pathsim --midlat-dist-nvis --snr 10, freedv raw tools). */
static const sim_mode_per_t NVIS[] = {
    { FREEDV_MODE_DATAC15, 0.20 }, { FREEDV_MODE_DATAC16, 0.20 },
    { FREEDV_MODE_DATAC13, 0.30 }, { FREEDV_MODE_DATAC14, 0.30 },
    { FREEDV_MODE_DATAC4,  0.45 }, { FREEDV_MODE_DATAC3,  0.67 },
    { FREEDV_MODE_DATAC1,  0.89 }, { FREEDV_MODE_DATAC17, 0.93 },
    { FREEDV_MODE_QAM16C2, 0.95 }, { MERCURY_MODE_PSK3,   0.05 },   /* as carousel_sim.c */
};

int main(int argc, char **argv)
{
    if (argc < 3) { fprintf(stderr, "usage: %s <seed> <channel> [bidir]\n", argv[0]); return 1; }
    uint64_t seed = (uint64_t)atoll(argv[1]);
    const char *chan_spec = argv[2];
    bool bidir = argc > 3 && strcmp(argv[3], "bidir") == 0;

    sim_channel_cfg_t chan = { .seed = seed, .per = 0.02, .guard_ms = getenv("AB_GUARD_MS") ? (uint32_t)atoi(getenv("AB_GUARD_MS")) : 150 };
    sim_t *s = sim_create(&chan, "A0AAA", "B0BBB");
    if (!s) { fprintf(stderr, "sim_create failed\n"); return 1; }

    /* The connect sees the channel's SNR -- it is a property of the path, and
     * both ARQs start from what the connect measured -- but not its loss:
     * the connect runs on the clean 2% floor (below). */
    if (strncmp(chan_spec, "cliff:", 6) == 0)
        sim_set_rx_snr(s, (float)atof(chan_spec + 6));
    else if (strcmp(chan_spec, "nvis") == 0)
        sim_set_rx_snr(s, 10.0f);
    else if (strncmp(chan_spec, "fade:", 5) == 0)
        sim_set_rx_snr(s, (float)atof(chan_spec + 5));

    arq_event_t listen = { .id = ARQ_EV_APP_LISTEN };
    sim_inject(s, sim_b(s), &listen);
    arq_event_t conn = { .id = ARQ_EV_APP_CONNECT };
    snprintf(conn.remote_call, CALLSIGN_MAX_SIZE, "%s", "B0BBB");
    sim_inject(s, sim_a(s), &conn);
    sim_run_until_idle(s, getenv("AB_CONNECT_MS") ? (uint64_t)atoll(getenv("AB_CONNECT_MS")) : 30000);
    if (sim_endpoint_session(sim_a(s))->conn_state != ARQ_CONN_CONNECTED) {
        printf("seed=%llu chan=%s delivered=0/8192 integrity=OK final_mode=-1 conn=NOCONNECT\n",
               (unsigned long long)seed, chan_spec);
        sim_destroy(s); return 0;
    }

    /* Apply channel after connect (connect always on the clean 2% floor). */
    if (strncmp(chan_spec, "awgn:", 5) == 0)
        sim_set_per(s, atof(chan_spec + 5));
    else if (strncmp(chan_spec, "cliff:", 6) == 0)
        sim_set_snr(s, atof(chan_spec + 6));
    else if (strcmp(chan_spec, "nvis") == 0)
        sim_set_mode_per(s, NVIS, (int)(sizeof(NVIS)/sizeof(NVIS[0])), 10.0f);
    else if (strncmp(chan_spec, "fade:", 5) == 0)
    {
        double m = 0, d = 0.5;
        sscanf(chan_spec + 5, "%lf:%lf", &m, &d);
        sim_set_fading(s, m, d);
    }
    /* "clean" leaves the 2% floor. */

    static uint8_t blob[8192], blob_b[8192];
    for (int i = 0; i < (int)sizeof(blob); i++) blob[i] = (uint8_t)((i * 13 + 7) & 0xFF);
    for (int i = 0; i < (int)sizeof(blob_b); i++) blob_b[i] = (uint8_t)((i * 29 + 3) & 0xFF);
    sim_endpoint_queue_tx(sim_a(s), blob, sizeof(blob));
    arq_event_t dready = { .id = ARQ_EV_APP_DATA_READY };
    sim_inject(s, sim_a(s), &dready);

    if (!bidir)
        sim_run_until_idle(s, 30 * 60 * 1000);
    else
    {
        static uint8_t tmp[65536];
        sim_set_half_duplex(s, true);
        if (getenv("SIM_CS"))
            sim_set_carrier_sense(s, true, (uint32_t)atoi(getenv("SIM_CS")));
        sim_endpoint_queue_tx(sim_b(s), blob_b, sizeof(blob_b));
        sim_inject(s, sim_b(s), &dready);
        uint64_t t0 = sim_clock_now(), done_ms = 0;
        sim_endpoint_gap_start(sim_a(s), t0);
        sim_endpoint_gap_start(sim_b(s), t0);
        bool stalled = false;
        /* AB_LIMIT_MIN: virtual minutes before giving up (default 30). */
        uint64_t limit_ms = (uint64_t)(getenv("AB_LIMIT_MIN") ? atoi(getenv("AB_LIMIT_MIN")) : 30) * 60000ULL;
        while (sim_clock_now() - t0 < limit_ms)
        {
            /* Both FSMs idle with nothing scheduled and a transfer still
             * short: nothing will ever move the clock again. */
            if (sim_run_until_idle(s, 1000) == 0)
            {
                stalled = true;
                break;
            }
            if (sim_endpoint_delivered(sim_b(s), tmp, sizeof(tmp)) >= sizeof(blob) &&
                sim_endpoint_delivered(sim_a(s), tmp, sizeof(tmp)) >= sizeof(blob_b))
            {
                done_ms = sim_clock_now() - t0;
                break;
            }
        }
        size_t nb = sim_endpoint_delivered(sim_a(s), tmp, sizeof(tmp));
        int ok_b = (nb <= sizeof(blob_b)) && memcmp(tmp, blob_b, nb) == 0;
        size_t na = sim_endpoint_delivered(sim_b(s), tmp, sizeof(tmp));
        int ok_a = (na <= sizeof(blob)) && memcmp(tmp, blob, na) == 0;
        /* The longest silence each application saw while its direction was
         * incomplete (until the whole run ended). */
        uint64_t tend = sim_clock_now();
        printf("seed=%llu chan=%s bidir a2b=%zu b2a=%zu integrity=%s done_ms=%llu collisions=%d gap_b=%llu gap_a=%llu%s\n",
               (unsigned long long)seed, chan_spec, na, nb,
               (ok_a && ok_b) ? "OK" : "CORRUPT", (unsigned long long)done_ms,
               sim_collisions(s),
               (unsigned long long)sim_endpoint_max_gap(sim_b(s), na >= sizeof(blob) ? 0 : tend),
               (unsigned long long)sim_endpoint_max_gap(sim_a(s), nb >= sizeof(blob_b) ? 0 : tend),
               stalled ? " STALLED" : "");
        sim_destroy(s);
        return (ok_a && ok_b) ? 0 : 2;
    }

    static uint8_t got[65536];
    size_t n = sim_endpoint_delivered(sim_b(s), got, sizeof(got));
    int ok = (n <= sizeof(blob)) && memcmp(got, blob, n) == 0;
    arq_session_t *sa = sim_endpoint_session(sim_a(s));
    printf("seed=%llu chan=%s delivered=%zu/%zu integrity=%s final_mode=%d conn=%d\n",
           (unsigned long long)seed, chan_spec, n, sizeof(blob),
           ok ? "OK" : "CORRUPT", sa->payload_mode, (int)sa->conn_state);
    sim_destroy(s);
    return ok ? 0 : 2;
}
