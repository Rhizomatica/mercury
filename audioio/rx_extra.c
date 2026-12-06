/* The extra receiver's audio over UDP, for receive diversity.  See
 * rx_extra.h.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "rx_extra.h"

#include <stdatomic.h>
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
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "resampler.h"
#include "ring_buffer_posix.h"

/* Four seconds at 8 kHz: the RX thread drains it every 20 ms chunk, so it
 * only fills while that thread is stalled. */
#define RX_EXTRA_RING_SAMPLES (4 * RESAMP_MODEM_FS)
#define RX_EXTRA_MAX_DATAGRAM 65536

static int              g_fd = -1;
static pthread_t        g_tid;
static _Atomic bool     g_running = false;
static int              g_channels = 1;
static resamp_rat_t    *g_rat;               /* NULL when the stream is 8 kHz */
static uint8_t         *g_ring_mem;
static cbuf_handle_t    g_ring;
static pthread_mutex_t  g_ring_lock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic uint64_t g_newest_ms = 0;     /* arrival of the newest sample in the ring */
static _Atomic uint64_t g_last_packet_ms = 0;
static _Atomic long     g_overflow = 0;

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

/* One datagram: first channel of S16LE frames -> int32 (the modem rings'
 * i16 << 16 convention) -> 8 kHz -> int16 into the ring. */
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
    int m = g_rat ? resamp_rat_process(g_rat, in32, n, out32) : n;
    const int32_t *src = g_rat ? out32 : in32;
    for (int i = 0; i < m; i++)
        out16[i] = (int16_t)(src[i] >> 16);

    uint64_t t = now_ms();
    atomic_store(&g_last_packet_ms, t ? t : 1);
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
        take_datagram(pkt, (size_t)len, in32, out32, out16);
    }

    free(pkt);
    free(in32);
    free(out32);
    free(out16);
    return NULL;
}

int rx_extra_start(const rx_extra_cfg_t *cfg)
{
    if (!cfg || cfg->port <= 0 || cfg->port > 65535 || cfg->rate <= 0)
    {
        HLOGE("rx-extra", "receive diversity: bad input settings");
        return -1;
    }
    if (atomic_load(&g_running))
        rx_extra_stop();

    g_channels = cfg->channels == 2 ? 2 : 1;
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

    g_fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)cfg->port);
    sa.sin_addr.s_addr = htonl(INADDR_ANY);
    const char *bind_addr = cfg->bind_addr && cfg->bind_addr[0] ? cfg->bind_addr : "0.0.0.0";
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
    HLOGI("rx-extra", "extra receiver: listening on udp %s:%d, %d Hz %s S16LE",
          bind_addr, cfg->port, cfg->rate, g_channels == 2 ? "stereo" : "mono");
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
