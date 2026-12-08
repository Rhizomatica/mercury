/* test_rx_extra -- the extra receiver's input for receive diversity
 * (audioio/rx_extra.c), end to end over loopback: datagrams sent to it come
 * out of rx_extra_read() as the modem's 8 kHz samples.
 *
 *   udp  raw S16LE, as GQRX sends;
 *   rtp  RTP S16BE, as ka9q-radio sends a channel: a lost packet comes out
 *        as silence, a sender other than the one asked for is ignored, the
 *        first channel of a stereo stream is taken, and the group may be a
 *        name.
 *
 * Unicast on 127.0.0.1, so it runs where multicast on loopback does not
 * (CI containers); the multicast join is the -x rtp transport's, in use on
 * the stations.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "unity.h"
#include "rx_extra.h"
#include "rtp_wire.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

void setUp(void) { }
void tearDown(void) { rx_extra_stop(); }

/* A UDP port free right now on 127.0.0.1. */
static int free_port(void)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in sa = { .sin_family = AF_INET, .sin_port = 0 };
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof(sa);
    TEST_ASSERT_EQUAL_INT(0, bind(fd, (struct sockaddr *)&sa, sizeof(sa)));
    TEST_ASSERT_EQUAL_INT(0, getsockname(fd, (struct sockaddr *)&sa, &len));
    close(fd);
    return ntohs(sa.sin_port);
}

static void send_to(int port, const uint8_t *p, size_t n)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in sa = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    TEST_ASSERT_EQUAL_INT((int)n, (int)sendto(fd, p, n, 0, (struct sockaddr *)&sa, sizeof(sa)));
    close(fd);
}

/* One RTP packet of n frames of ch channels, S16BE; channel 0 carries v0+i,
 * the others -1. */
static void send_rtp(int port, uint32_t ssrc, uint16_t seq, uint32_t ts, int n, int ch, int16_t v0)
{
    uint8_t pkt[RTP_WIRE_HDR_BYTES + 2 * 2 * 480];
    pkt[0] = 0x80;
    pkt[1] = 125;
    rtp_wire_wr_be(pkt + 2, seq, 2);
    rtp_wire_wr_be(pkt + 4, ts, 4);
    rtp_wire_wr_be(pkt + 8, ssrc, 4);
    uint8_t *q = pkt + RTP_WIRE_HDR_BYTES;
    for (int i = 0; i < n; i++)
        for (int c = 0; c < ch; c++, q += 2)
            rtp_wire_wr_be(q, (uint16_t)(c ? -1 : (int16_t)(v0 + i)), 2);
    send_to(port, pkt, (size_t)(q - pkt));
}

/* Up to want samples, waiting at most 2 s for them. */
static int read_n(int16_t *out, int want)
{
    int got = 0;
    for (int t = 0; t < 400 && got < want; t++)
    {
        got += rx_extra_read(out + got, want - got, NULL);
        if (got < want)
            usleep(5000);
    }
    return got;
}

void test_udp_s16le(void)
{
    int port = free_port();
    rx_extra_cfg_t cfg = { .rtp = false, .bind_addr = "127.0.0.1", .port = port,
                           .rate = 8000, .channels = 1 };
    TEST_ASSERT_EQUAL_INT(0, rx_extra_start(&cfg));
    uint8_t p[320];
    for (int i = 0; i < 160; i++)
    {
        int16_t v = (int16_t)(1000 + i);
        p[2 * i] = (uint8_t)(v & 0xff);
        p[2 * i + 1] = (uint8_t)((uint16_t)v >> 8);
    }
    send_to(port, p, sizeof(p));
    int16_t out[160];
    TEST_ASSERT_EQUAL_INT(160, read_n(out, 160));
    for (int i = 0; i < 160; i++)
        TEST_ASSERT_EQUAL_INT16(1000 + i, out[i]);
}

void test_rtp_s16be_and_a_lost_packet_is_silence(void)
{
    int port = free_port();
    rx_extra_cfg_t cfg = { .rtp = true, .rtp_group = "127.0.0.1", .rtp_port = port,
                           .rate = 8000, .channels = 1 };
    TEST_ASSERT_EQUAL_INT(0, rx_extra_start(&cfg));
    send_rtp(port, 7, 1, 1000, 160, 1, 100);
    send_rtp(port, 7, 2, 1160, 160, 1, 300);
    /* seq 3 (ts 1320) lost */
    send_rtp(port, 7, 4, 1480, 160, 1, 500);
    int16_t out[640];
    TEST_ASSERT_EQUAL_INT(640, read_n(out, 640));
    for (int i = 0; i < 160; i++)
    {
        TEST_ASSERT_EQUAL_INT16(100 + i, out[i]);
        TEST_ASSERT_EQUAL_INT16(300 + i, out[160 + i]);
        TEST_ASSERT_EQUAL_INT16(0, out[320 + i]);
        TEST_ASSERT_EQUAL_INT16(500 + i, out[480 + i]);
    }
    /* a late copy of the lost one is dropped, not spliced in */
    send_rtp(port, 7, 3, 1320, 160, 1, 700);
    send_rtp(port, 7, 5, 1640, 160, 1, 900);
    TEST_ASSERT_EQUAL_INT(160, read_n(out, 160));
    TEST_ASSERT_EQUAL_INT16(900, out[0]);
}

void test_rtp_only_the_ssrc_asked_for(void)
{
    int port = free_port();
    rx_extra_cfg_t cfg = { .rtp = true, .rtp_group = "127.0.0.1", .rtp_port = port,
                           .rtp_ssrc = 42, .rate = 8000, .channels = 1 };
    TEST_ASSERT_EQUAL_INT(0, rx_extra_start(&cfg));
    send_rtp(port, 7, 1, 0, 160, 1, 100);       /* another channel of the same group */
    send_rtp(port, 42, 1, 5000, 160, 1, 300);
    int16_t out[320];
    TEST_ASSERT_EQUAL_INT(160, read_n(out, 320));
    TEST_ASSERT_EQUAL_INT16(300, out[0]);
}

void test_rtp_stereo_takes_the_first_channel(void)
{
    int port = free_port();
    rx_extra_cfg_t cfg = { .rtp = true, .rtp_group = "127.0.0.1", .rtp_port = port,
                           .rate = 8000, .channels = 2 };
    TEST_ASSERT_EQUAL_INT(0, rx_extra_start(&cfg));
    send_rtp(port, 7, 1, 0, 160, 2, 100);
    int16_t out[160];
    TEST_ASSERT_EQUAL_INT(160, read_n(out, 160));
    for (int i = 0; i < 160; i++)
        TEST_ASSERT_EQUAL_INT16(100 + i, out[i]);
}

void test_rtp_group_by_name(void)
{
    int port = free_port();
    rx_extra_cfg_t cfg = { .rtp = true, .rtp_group = "localhost", .rtp_port = port,
                           .rate = 8000, .channels = 1 };
    TEST_ASSERT_EQUAL_INT(0, rx_extra_start(&cfg));
    send_rtp(port, 7, 1, 0, 160, 1, 100);
    int16_t out[160];
    TEST_ASSERT_EQUAL_INT(160, read_n(out, 160));
    TEST_ASSERT_EQUAL_INT16(100, out[0]);
}

void test_rtp_needs_a_group(void)
{
    rx_extra_cfg_t cfg = { .rtp = true, .rtp_group = "", .rtp_port = 5004,
                           .rate = 8000, .channels = 1 };
    TEST_ASSERT_EQUAL_INT(-1, rx_extra_start(&cfg));
    TEST_ASSERT_FALSE(rx_extra_running());
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_udp_s16le);
    RUN_TEST(test_rtp_s16be_and_a_lost_packet_is_silence);
    RUN_TEST(test_rtp_only_the_ssrc_asked_for);
    RUN_TEST(test_rtp_stereo_takes_the_first_channel);
    RUN_TEST(test_rtp_group_by_name);
    RUN_TEST(test_rtp_needs_a_group);
    return UNITY_END();
}
