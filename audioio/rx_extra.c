/* The extra receiver's audio over UDP, for receive diversity.  See
 * rx_extra.h.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "rx_extra.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hermes_log.h"

#ifdef _WIN32

int rx_extra_start(const rx_extra_cfg_t *cfg)
{
    (void)cfg;
    HLOGE("rx-extra", "receive diversity: the UDP audio input is not available on Windows yet");
    return -1;
}
void rx_extra_stop(void) {}
bool rx_extra_running(void) { return false; }
int rx_extra_read(int16_t *out, int max, uint64_t *newest_ms)
{
    (void)out; (void)max; (void)newest_ms;
    return 0;
}
void rx_extra_discard(void) {}
uint64_t rx_extra_last_packet_ms(void) { return 0; }

#else /* !_WIN32 */

#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "resampler.h"
#include "ring_buffer_posix.h"
#include "rtp_sock.h"
#include "rtp_wire.h"

/* Four seconds at 8 kHz: the RX thread drains it every 20 ms chunk, so it
 * only fills while that thread is stalled. */
#define RX_EXTRA_RING_SAMPLES (4 * RESAMP_MODEM_FS)
#define RX_EXTRA_MAX_DATAGRAM 65536

static int              g_fd = -1;
static pthread_t        g_tid;
static _Atomic bool     g_running = false;
static int              g_channels = 1;
static int              g_rate = 8000;       /* the stream's, as configured */
static resamp_rat_t    *g_rat;               /* NULL when the stream is 8 kHz */
static uint8_t         *g_ring_mem;
static cbuf_handle_t    g_ring;
static pthread_mutex_t  g_ring_lock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic uint64_t g_newest_ms = 0;     /* arrival of the newest sample in the ring */
static _Atomic uint64_t g_last_packet_ms = 0;
static _Atomic long     g_overflow = 0;

/* RTP input */
#define RX_EXTRA_RTP_SWITCH_MS 1000          /* follow a new sender after this much
                                                silence from the current one       */
static bool             g_rtp = false;
static uint32_t         g_rtp_ssrc_want;
static rtp_wire_rx      g_rtp_rx;
static int32_t          g_rtp_max_gap;       /* 1 s at the stream's rate */
static uint64_t         g_rtp_filled, g_rtp_last_log_ms;
#define RX_EXTRA_RTP_IGNORED   8             /* other senders remembered as logged */
static uint32_t         g_rtp_ignored[RX_EXTRA_RTP_IGNORED];
static int              g_rtp_nignored;      /* logged so far (the first 8 kept) */
static int              g_rtp_pt = -1;       /* the current sender's payload type */

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

/* n samples of the stream (int32, the modem rings' i16 << 16 convention)
 * -> 8 kHz -> int16 into the ring. */
static void push_samples(const int32_t *in32, int n, int32_t *out32, int16_t *out16, uint64_t t)
{
    if (n <= 0)
        return;
    int m = g_rat ? resamp_rat_process(g_rat, in32, n, out32) : n;
    const int32_t *src = g_rat ? out32 : in32;
    for (int i = 0; i < m; i++)
        out16[i] = (int16_t)(src[i] >> 16);
    if (m <= 0)
        return;
    size_t bytes = (size_t)m * sizeof(int16_t);
    pthread_mutex_lock(&g_ring_lock);
    if (circular_buf_free_size(g_ring) < bytes)
    {
        /* Nobody is reading (the RX thread is stalled or diversity is not
         * being drained): keep the newest audio, drop what is waiting. */
        clear_buffer(g_ring);
        long o = atomic_fetch_add(&g_overflow, 1) + 1;
        if (o == 1 || o % 100 == 0)
            HLOGW("rx-extra", "extra receiver buffer overflowed %ld times; dropping old audio", o);
    }
    write_buffer(g_ring, (uint8_t *)out16, bytes);
    atomic_store(&g_newest_ms, t);
    pthread_mutex_unlock(&g_ring_lock);
}

/* One UDP datagram: first channel of S16LE frames. */
static void take_datagram(const uint8_t *p, size_t len, int32_t *in32, int32_t *out32,
                          int16_t *out16)
{
    size_t frame = (size_t)g_channels * 2;
    int n = (int)(len / frame);
    if (n <= 0)
        return;
    for (int i = 0; i < n; i++)
    {
        const uint8_t *s = p + (size_t)i * frame;
        int16_t v = (int16_t)((uint16_t)s[0] | ((uint16_t)s[1] << 8));
        in32[i] = (int32_t)v * 65536;
    }
    uint64_t t = now_ms();
    atomic_store(&g_last_packet_ms, t ? t : 1);
    push_samples(in32, n, out32, out16, t);
}

/* One RTP packet: first channel of S16BE frames, after the silence for any
 * packets lost before it.  max_in bounds one push (the scratch buffers). */
static void take_rtp(const uint8_t *p, size_t len, int32_t *in32, int32_t *out32,
                     int16_t *out16, int max_in)
{
    rtp_wire_hdr h;
    if (rtp_wire_parse(p, len, &h) != 0)
        return;
    size_t frame = (size_t)g_channels * 2;
    int n = (int)(h.payload_len / frame);
    uint64_t t = now_ms();
    bool new_stream;
    int32_t fill = rtp_wire_rx_take(&g_rtp_rx, &h, (uint32_t)(n > 0 ? n : 0), g_rtp_ssrc_want, t,
                                    RX_EXTRA_RTP_SWITCH_MS, g_rtp_max_gap, &new_stream);
    if (fill < 0)
    {
        /* A group can carry several channels (ka9q-radio's often do): say
         * once which other senders are being ignored, so a wrong pick shows. */
        if (!(g_rtp_rx.have && h.ssrc == g_rtp_rx.ssrc))
        {
            bool seen = false;
            int k = g_rtp_nignored < RX_EXTRA_RTP_IGNORED ? g_rtp_nignored : RX_EXTRA_RTP_IGNORED;
            for (int i = 0; i < k && !seen; i++)
                seen = g_rtp_ignored[i] == h.ssrc;
            if (!seen && g_rtp_nignored <= RX_EXTRA_RTP_IGNORED)
            {
                if (g_rtp_nignored < RX_EXTRA_RTP_IGNORED)
                    HLOGW("rx-extra", "extra receiver: ignoring RTP from ssrc %u (taking ssrc %u; "
                          "rtp_ssrc picks one)", h.ssrc,
                          g_rtp_rx.have ? g_rtp_rx.ssrc : g_rtp_ssrc_want);
                else
                    HLOGW("rx-extra", "extra receiver: ignoring RTP from more senders "
                          "(not logged further)");
                if (g_rtp_nignored < RX_EXTRA_RTP_IGNORED)
                    g_rtp_ignored[g_rtp_nignored] = h.ssrc;
                g_rtp_nignored++;
            }
        }
        return;
    }
    if (new_stream)
    {
        HLOGI("rx-extra", "extra receiver: RTP stream from ssrc %u (payload type %u)", h.ssrc, h.pt);
        /* The samples are always read as S16BE at the configured rate and
         * channels: RTP has no fixed table for the rest (ka9q-radio assigns
         * its types per channel), but PT 125 is 8 kHz mono S16BE wherever
         * it is used (rtp_wire.h), so a mismatch there is certain. */
        if (h.pt == RTP_WIRE_PT && (g_rate != 8000 || g_channels != 1))
            HLOGW("rx-extra", "extra receiver: payload type %u is 8000 Hz mono, but "
                  "[diversity] says %d Hz %s: set sample_rate = 8000, channels = 1",
                  h.pt, g_rate, g_channels == 2 ? "stereo" : "mono");
        g_rtp_pt = h.pt;
    }
    else if (h.pt != g_rtp_pt)
    {
        /* the channel was reconfigured (to Opus, say): its samples are read
         * as S16BE all the same, and come out as noise */
        HLOGW("rx-extra", "extra receiver: payload type changed from %d to %u mid-stream; "
              "the audio is still read as S16BE, so a channel no longer sending "
              "S16BE PCM decodes as noise", g_rtp_pt, h.pt);
        g_rtp_pt = h.pt;
    }
    atomic_store(&g_last_packet_ms, t ? t : 1);
    if (fill > 0)
    {
        memset(in32, 0, sizeof(int32_t) * (size_t)(fill < max_in ? fill : max_in));
        for (int32_t left = fill; left > 0;)
        {
            int k = left < max_in ? (int)left : max_in;
            push_samples(in32, k, out32, out16, t);
            left -= k;
        }
        g_rtp_filled += (uint64_t)fill;
        if (t - g_rtp_last_log_ms >= 10000)
        {
            HLOGW("rx-extra", "extra receiver: RTP gap, %llu samples of silence inserted so far",
                  (unsigned long long)g_rtp_filled);
            g_rtp_last_log_ms = t;
        }
    }
    if (n > max_in)
        n = max_in;
    for (int i = 0; i < n; i++)
        in32[i] = rtp_wire_s16be_to_ring(h.payload + (size_t)i * frame);
    push_samples(in32, n, out32, out16, t);
}

static void *reader_thread(void *arg)
{
    (void)arg;
    uint8_t *pkt  = malloc(RX_EXTRA_MAX_DATAGRAM);
    int max_in = RX_EXTRA_MAX_DATAGRAM / 2;
    int max_out = g_rat ? resamp_rat_max_out(g_rat, max_in) : max_in;
    int32_t *in32  = malloc(sizeof(int32_t) * (size_t)max_in);
    int32_t *out32 = malloc(sizeof(int32_t) * (size_t)max_out);
    int16_t *out16 = malloc(sizeof(int16_t) * (size_t)(max_out > max_in ? max_out : max_in));
    if (!pkt || !in32 || !out32 || !out16)
    {
        HLOGE("rx-extra", "out of memory; extra receiver stopped");
        atomic_store(&g_running, false);
    }

    while (atomic_load(&g_running))
    {
        struct pollfd pfd = { .fd = g_fd, .events = POLLIN };
        int r = poll(&pfd, 1, 200);          /* bounded: rx_extra_stop is seen */
        if (r <= 0)
            continue;
        ssize_t len = recv(g_fd, pkt, RX_EXTRA_MAX_DATAGRAM, 0);
        if (len <= 0)
        {
            if (len < 0 && errno != EINTR && errno != EAGAIN)
                HLOGW("rx-extra", "recv: %s", strerror(errno));
            continue;
        }
        if (g_rtp)
            take_rtp(pkt, (size_t)len, in32, out32, out16, max_in);
        else
            take_datagram(pkt, (size_t)len, in32, out32, out16);
    }

    free(pkt);
    free(in32);
    free(out32);
    free(out16);
    return NULL;
}

/* The RTP socket: bound to the group and joined on iface for a multicast
 * group (several programs can listen to one group), bound to the address
 * itself for a unicast one.  The group may be a name (ka9q-radio announces
 * its streams as e.g. "hf-pcm.local"); it is resolved once, here.  -1 on
 * failure, logged. */
static int open_rtp(const rx_extra_cfg_t *cfg, char *desc, size_t desc_sz)
{
    const char *group = cfg->rtp_group && cfg->rtp_group[0] ? cfg->rtp_group : NULL;
    const char *iface = cfg->rtp_iface && cfg->rtp_iface[0] ? cfg->rtp_iface : NULL;
    if (!group)
    {
        HLOGE("rx-extra", "receive diversity: input = rtp needs rtp_group");
        return -1;
    }
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    int gai = getaddrinfo(group, NULL, &hints, &res);
    if (gai != 0 || !res)
    {
        HLOGE("rx-extra", "receive diversity: cannot resolve rtp_group '%s': %s",
              group, gai_strerror(gai));
        if (res) freeaddrinfo(res);
        return -1;
    }
    struct in_addr addr = ((struct sockaddr_in *)res->ai_addr)->sin_addr;
    freeaddrinfo(res);
    bool mcast = IN_MULTICAST(ntohl(addr.s_addr));

    int fd = socket(AF_INET, SOCK_DGRAM, 0), one = 1;
    if (fd < 0)
    {
        HLOGE("rx-extra", "receive diversity: socket: %s", strerror(errno));
        return -1;
    }
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
#ifdef SO_REUSEPORT
    setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one));
#endif
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)cfg->rtp_port);
    sa.sin_addr = addr;
    struct ip_mreq m;
    memset(&m, 0, sizeof(m));
    m.imr_multiaddr = addr;
    m.imr_interface.s_addr = htonl(INADDR_ANY);
    char a[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &addr, a, sizeof(a));
    if ((mcast && iface && !rtp_iface_addr(iface, &m.imr_interface)) ||
        bind(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0 ||
        (mcast && setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &m, sizeof(m)) != 0))
    {
        HLOGE("rx-extra", "receive diversity: cannot listen on rtp %s (%s):%d%s%s: %s",
              group, a, cfg->rtp_port, iface ? " on " : "", iface ? iface : "", strerror(errno));
        close(fd);
        return -1;
    }
    snprintf(desc, desc_sz, "rtp %s (%s):%d%s%s", group, a, cfg->rtp_port,
             iface ? " on " : "", iface ? iface : "");
    return fd;
}

int rx_extra_start(const rx_extra_cfg_t *cfg)
{
    if (!cfg || (!cfg->rtp && (cfg->port <= 0 || cfg->port > 65535)) || cfg->rate <= 0)
    {
        HLOGE("rx-extra", "receive diversity: bad input settings");
        return -1;
    }
    if (atomic_load(&g_running))
        rx_extra_stop();

    g_channels = cfg->channels == 2 ? 2 : 1;
    g_rate = cfg->rate;
    g_rat = NULL;
    if (cfg->rate != RESAMP_MODEM_FS)
    {
        g_rat = resamp_rat_create(cfg->rate, RESAMP_MODEM_FS);
        if (!g_rat)
        {
            HLOGE("rx-extra", "receive diversity: cannot resample %d Hz to %d Hz",
                  cfg->rate, RESAMP_MODEM_FS);
            return -1;
        }
    }

    size_t ring_bytes = RX_EXTRA_RING_SAMPLES * sizeof(int16_t);
    g_ring_mem = malloc(ring_bytes);
    g_ring = g_ring_mem ? circular_buf_init(g_ring_mem, ring_bytes) : NULL;
    if (!g_ring)
    {
        HLOGE("rx-extra", "receive diversity: out of memory");
        free(g_ring_mem);
        g_ring_mem = NULL;
        resamp_rat_free(g_rat);
        g_rat = NULL;
        return -1;
    }

    char desc[160];
    const char *bind_addr = cfg->bind_addr && cfg->bind_addr[0] ? cfg->bind_addr : "0.0.0.0";
    g_rtp = cfg->rtp;
    if (g_rtp)
    {
        if (cfg->rtp_port <= 0 || cfg->rtp_port > 65535)
        {
            HLOGE("rx-extra", "receive diversity: bad rtp_port %d", cfg->rtp_port);
            rx_extra_stop();
            return -1;
        }
        memset(&g_rtp_rx, 0, sizeof(g_rtp_rx));
        g_rtp_ssrc_want = cfg->rtp_ssrc;
        g_rtp_max_gap = cfg->rate;                 /* fill up to 1 s; beyond: resync */
        g_rtp_filled = g_rtp_last_log_ms = 0;
        g_rtp_nignored = 0;
        g_rtp_pt = -1;
        g_fd = open_rtp(cfg, desc, sizeof(desc));
        if (g_fd < 0)
        {
            rx_extra_stop();
            return -1;
        }
    }
    else
    {
        g_fd = socket(AF_INET, SOCK_DGRAM, 0);
        struct sockaddr_in sa;
        memset(&sa, 0, sizeof(sa));
        sa.sin_family = AF_INET;
        sa.sin_port = htons((uint16_t)cfg->port);
        sa.sin_addr.s_addr = htonl(INADDR_ANY);
        int one = 1;
        if (g_fd < 0 ||
            inet_pton(AF_INET, bind_addr, &sa.sin_addr) != 1 ||
            setsockopt(g_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) != 0 ||
            bind(g_fd, (struct sockaddr *)&sa, sizeof(sa)) != 0)
        {
            HLOGE("rx-extra", "receive diversity: cannot listen on %s:%d: %s",
                  bind_addr, cfg->port, strerror(errno));
            rx_extra_stop();
            return -1;
        }
        snprintf(desc, sizeof(desc), "udp %s:%d", bind_addr, cfg->port);
    }
    /* A larger socket buffer rides out a stalled reader without loss. */
    int rcvbuf = 1 << 20;
    setsockopt(g_fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));

    atomic_store(&g_newest_ms, 0);
    atomic_store(&g_last_packet_ms, 0);
    atomic_store(&g_overflow, 0);
    atomic_store(&g_running, true);
    if (pthread_create(&g_tid, NULL, reader_thread, NULL) != 0)
    {
        atomic_store(&g_running, false);
        HLOGE("rx-extra", "receive diversity: cannot start the reader thread");
        rx_extra_stop();
        return -1;
    }
    HLOGI("rx-extra", "extra receiver: listening on %s, %d Hz %s %s",
          desc, cfg->rate, g_channels == 2 ? "stereo" : "mono", g_rtp ? "S16BE" : "S16LE");
    if (g_rtp && g_rtp_ssrc_want)
        HLOGI("rx-extra", "extra receiver: RTP from ssrc %u only", g_rtp_ssrc_want);
    return 0;
}

void rx_extra_stop(void)
{
    if (atomic_exchange(&g_running, false))
        pthread_join(g_tid, NULL);
    if (g_fd >= 0)
    {
        close(g_fd);
        g_fd = -1;
    }
    pthread_mutex_lock(&g_ring_lock);
    if (g_ring)
    {
        circular_buf_free(g_ring);
        g_ring = NULL;
    }
    free(g_ring_mem);
    g_ring_mem = NULL;
    pthread_mutex_unlock(&g_ring_lock);
    resamp_rat_free(g_rat);
    g_rat = NULL;
}

bool rx_extra_running(void)
{
    return atomic_load(&g_running);
}

int rx_extra_read(int16_t *out, int max, uint64_t *newest_ms)
{
    if (!out || max <= 0)
        return 0;
    pthread_mutex_lock(&g_ring_lock);
    if (!g_ring)
    {
        pthread_mutex_unlock(&g_ring_lock);
        return 0;
    }
    size_t have = size_buffer(g_ring) / sizeof(int16_t);
    int n = have < (size_t)max ? (int)have : max;
    if (n > 0)
        read_buffer(g_ring, (uint8_t *)out, (size_t)n * sizeof(int16_t));
    if (newest_ms)
        *newest_ms = atomic_load(&g_newest_ms);
    pthread_mutex_unlock(&g_ring_lock);
    return n;
}

void rx_extra_discard(void)
{
    pthread_mutex_lock(&g_ring_lock);
    if (g_ring)
        clear_buffer(g_ring);
    pthread_mutex_unlock(&g_ring_lock);
}

uint64_t rx_extra_last_packet_ms(void)
{
    return atomic_load(&g_last_packet_ms);
}

#endif /* !_WIN32 */
