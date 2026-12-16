/* tests/datalink_arq/car_comp_bench.c -- what the carousel's payload
 * compression (car_comp.c, PPMd7, #506) costs a CPU, so it can be run on the
 * machine that matters (a Pi 4) and not only on a desktop.  Not part of
 * `make test`:
 *
 *   make car_comp_bench && ./car_comp_bench [file ...]
 *
 * Each input is cut into blocks as the carousel cuts them (2299 bytes of room,
 * the top rungs'; 275, the BW500 floor's with ROOM=275) and sent through a
 * sending model, then decoded or absorbed through a receiving one, exactly as
 * the data plane does.  Without files it runs a synthetic text and random
 * bytes.  Reported: CPU seconds (the process's own, not wall clock), the rate
 * in KB of application bytes a second, for the sender and the receiver
 * separately, the ratio, and how many blocks went stored.  For scale: the
 * channel moves at most ~2.5 KB/s, so a rate of even 100 KB/s is 2.5 % of one
 * core at the channel's fastest.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "car_comp.h"

static double cpu_s(void)
{
    struct timespec t;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t);
    return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}

static uint32_t rng = 20261216u;
static uint32_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng; }   /* xorshift32: not an LCG, whose low bytes cycle */

static size_t synth_text(uint8_t *out, size_t len)
{
    static const char *w[] = { "the", "of", "and", "to", "in", "a", "is", "that", "it", "was", "for", "on",
        "are", "with", "as", "this", "be", "at", "have", "from", "message", "station", "weather", "report",
        "grid", "relay", "forecast", "winds", "knots", "seas", "feet", "swell", "high", "low", "pressure",
        "mb", "north", "south", "east", "west", "tonight", "tomorrow", "chance", "showers" };
    size_t pos = 0;
    while (pos + 14 < len) {
        const char *s = w[rnd() % (sizeof w / sizeof *w)];
        size_t l = strlen(s);
        memcpy(out + pos, s, l); pos += l;
        out[pos++] = rnd() % 9 ? ' ' : (rnd() % 4 ? '.' : '\n');
    }
    return pos;
}

/* One input through the models; returns false if a block did not round-trip. */
static bool run(const char *name, const uint8_t *data, size_t len, size_t room)
{
    uint8_t *enc_buf = malloc(room + 16), *out = malloc(0x10000);
    void *enc = car_comp_open(), *dec = car_comp_open();
    if (!enc_buf || !out || !enc || !dec) { fprintf(stderr, "out of memory\n"); return false; }
    size_t off = 0, blocks = 0, stored = 0, wire = 0;
    double t_enc = 0, t_dec = 0;
    bool ok = true;
    while (off < len) {
        size_t avail = len - off > 18432 ? 18432 : len - off, used = 0;
        double t0 = cpu_s();
        size_t clen = car_comp_encode(enc, data + off, avail, enc_buf, room, &used);
        if (!used) {                       /* too small a room for even one byte: not this bench's case */
            used = avail < room ? avail : room;
            car_comp_absorb(enc, data + off, used);
            clen = 0;
        }
        double t1 = cpu_s();
        t_enc += t1 - t0;
        if (clen && clen < used) {
            size_t n = car_comp_decode(dec, enc_buf, clen, out, 0xFFFF);
            if (n != used || memcmp(out, data + off, used)) ok = false;
            wire += clen + 1;
        } else {
            car_comp_absorb(dec, data + off, used);
            stored++; wire += used + 1;
        }
        t_dec += cpu_s() - t1;
        off += used; blocks++;
    }
    printf("%-22s %8zu B in %5zu blocks (%zu stored): ratio %.2f   send %7.1f KB/s   receive %7.1f KB/s   %s\n",
           name, len, blocks, stored, (double)len / (double)wire,
           t_enc > 0 ? (double)len / 1024.0 / t_enc : 0.0, t_dec > 0 ? (double)len / 1024.0 / t_dec : 0.0,
           ok ? "round-trip ok" : "ROUND-TRIP FAILED");
    car_comp_free(enc); car_comp_free(dec); free(enc_buf); free(out);
    return ok;
}

int main(int argc, char **argv)
{
    const size_t room = getenv("ROOM") ? (size_t)atoi(getenv("ROOM")) : 2299;
    bool ok = true;
    printf("car_comp: PPMd7 order %d, %u KB a model, two a session; block room %zu B\n",
           CAR_COMP_ORDER, (unsigned)(CAR_COMP_MEM >> 10), room);
    if (argc > 1) {
        for (int i = 1; i < argc; i++) {
            FILE *f = fopen(argv[i], "rb");
            if (!f) { perror(argv[i]); ok = false; continue; }
            fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
            uint8_t *d = malloc((size_t)n + 1);
            if (d && fread(d, 1, (size_t)n, f) == (size_t)n) ok &= run(argv[i], d, (size_t)n, room);
            free(d); fclose(f);
        }
    } else {
        size_t n = 1u << 20;
        uint8_t *t = malloc(n), *r = malloc(n);
        size_t tn = synth_text(t, n);
        for (size_t i = 0; i < n; i++) r[i] = (uint8_t)rnd();
        ok &= run("synthetic text, 1 MB", t, tn, room);
        ok &= run("synthetic text, 32 KB", t, 32768, room);
        ok &= run("random bytes, 1 MB", r, n, room);
        ok &= run("random bytes, 32 KB", r, 32768, room);
        free(t); free(r);
    }
    return ok ? 0 : 1;
}
