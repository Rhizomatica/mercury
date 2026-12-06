/* The extra receiver's audio, for receive diversity (#532).
 *
 * A second receiver -- an SDR such as an RTL-SDR under GQRX, or a second
 * radio's audio forwarded by any tool -- streams its demodulated audio to
 * Mercury as raw PCM over UDP: signed 16-bit little-endian, mono or
 * interleaved stereo (the first channel is used), at any rate the rational
 * resampler supports (GQRX sends 48000 Hz mono to port 7355).  This reads it
 * on its own thread, resamples it to the modem's 8 kHz and holds it for the
 * RX thread, which takes it with rx_extra_read() without ever blocking.
 *
 * It is not a capture device: the main audio path is untouched, and the
 * modem decodes this stream with decoders of its own (modem.c, "Receive
 * diversity").  One implementation per build, like the rest of audioio.h:
 * audioio/rx_extra.c for the standalone build (POSIX only for now; on
 * Windows rx_extra_start() refuses), host/audio_host.c's stub when a host
 * program owns the audio.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef MERCURY_RX_EXTRA_H
#define MERCURY_RX_EXTRA_H

#include <stdbool.h>
#include <stdint.h>

#define RX_EXTRA_DEFAULT_PORT  7355    /* GQRX's UDP audio port */
#define RX_EXTRA_DEFAULT_RATE  48000   /* ...and its rate        */

typedef struct {
    const char *bind_addr;   /* NULL or "" = every interface               */
    int         port;        /* UDP port to listen on                      */
    int         rate;        /* the stream's sample rate, Hz               */
    int         channels;    /* 1 = mono, 2 = interleaved stereo (left used) */
} rx_extra_cfg_t;

/* Open the socket and start the reader.  0 on success, -1 (logged) when the
 * port cannot be bound, the rate is not supported, or the build has no
 * implementation. */
int  rx_extra_start(const rx_extra_cfg_t *cfg);
/* Stop the reader and release everything.  Safe when not started. */
void rx_extra_stop(void);
bool rx_extra_running(void);

/* Up to max 8 kHz samples, whatever has arrived; never blocks.  *newest_ms
 * (optional) gets the monotonic time the newest of them arrived.  Returns the
 * number of samples, 0 when none are waiting. */
int  rx_extra_read(int16_t *out, int max, uint64_t *newest_ms);

/* Drop whatever is waiting (audio from our own transmission). */
void rx_extra_discard(void);

/* When the last packet arrived (monotonic ms), 0 if none yet: whether the
 * stream is alive, for the log. */
uint64_t rx_extra_last_packet_ms(void);

#endif /* MERCURY_RX_EXTRA_H */
