/* modem/mfsk_cs_power.h -- the carrier-sense continuation test's power ratio (#691).
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Another station's burst X that began inside a held burst (the host) is still on
 * the air once the host has ended; a phantom -- a preamble-shaped stretch of the
 * host's payload -- is noise there.  So, with the host's end behind us, compare the
 * mean power of the baseband over a region just past it with the channel's noise
 * floor: about 1 for noise, above it for a burst.  It needs no symbol alignment, so
 * a sample-clock error cannot spoil it.
 *
 * The floor is the quietest block of the region's length in the audio BEFORE the host
 * began, and only that: the audio from the host's start on holds the host's signal,
 * and a window that begins with the host (the window is cleared after every decode,
 * so a burst often follows with no quiet audio ahead of it) has no noise to compare
 * with.  Then there is no verdict, and the caller keeps the carrier: a real burst
 * must not be released for want of a reference.
 *
 * Known limit, pinned by tests/modem/test_mfsk_cs_power.c: the floor is the one
 * from before the host.  If the noise has FALLEN since, a weak burst on top of the
 * lower floor can read about 1 and be released; if it has ROSEN, a phantom reads
 * above the threshold and is held, as it is without the test.
 */
#ifndef MFSK_CS_POWER_H
#define MFSK_CS_POWER_H

#include <complex.h>

/* Mean |x|^2 of bf[from .. from + len). */
static inline double mfsk_cs_mean_power(const double complex *bf, long from, long len)
{
    double p = 0.0;
    for (long i = from; i < from + len; i++)
        p += creal(bf[i] * conj(bf[i]));
    return len > 0 ? p / (double)len : 0.0;
}

/* The ratio of the power over bf[from .. from + len) to the quietest block of len samples
 * in bf[0 .. ref_end) (blocks step by len / 2).  Returns 1 and sets *ratio when it can
 * judge; 0 when it cannot (the region is not all in bf[0 .. bf_len), ref_end holds no
 * whole block, or the quietest block has no power at all): no verdict. */
static inline int mfsk_cs_power_ratio(const double complex *bf, long bf_len, long from, long len,
                                      long ref_end, double *ratio)
{
    if (len <= 0 || from < 0 || from + len > bf_len || ref_end < len)
        return 0;
    if (ref_end > bf_len)
        ref_end = bf_len;
    double floor_p = -1.0;
    for (long b = 0; b + len <= ref_end; b += len / 2 > 0 ? len / 2 : 1)
    {
        double p = mfsk_cs_mean_power(bf, b, len);
        if (p > 1e-12 && (floor_p < 0.0 || p < floor_p))
            floor_p = p;
    }
    if (floor_p <= 0.0)
        return 0;
    *ratio = mfsk_cs_mean_power(bf, from, len) / floor_p;
    return 1;
}

#endif
