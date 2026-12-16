/* Comparing Windows audio device names across an instance renumbering.
 *
 * Windows names a capture or playback endpoint "<endpoint> (<device>)", and
 * when a second instance of the same USB device has been seen on the
 * machine it puts an instance number in front of the device part:
 * "TS-590SG RECEIVE (6- USB Audio CODEC )".  That number changes when the
 * codec moves to another USB port or another computer, so the name saved
 * with the device id stops matching exactly.  On air (K7EK 2026-12-15) the
 * saved "TS-590SG RECEIVE  (USB Audio CODEC )" did not find
 * "TS-590SG RECEIVE (6- USB Audio CODEC )" after a move to another PC, and
 * the engine started with no audio until the operator chose it again.
 *
 * dev_name_same_but_instance() compares two names with the instance number
 * dropped, runs of blanks folded to one, and case ignored.  It is only a
 * fallback for when no device carries the saved name exactly; the caller
 * still binds only when exactly one device matches, so two identical codecs
 * ("(2- ...)" and "(3- ...)") are never guessed between.
 *
 * Kept in a header (like pcm24.h) so it is unit-testable without a sound
 * card: tests/audioio/test_dev_name.c.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef AUDIOIO_DEV_NAME_H
#define AUDIOIO_DEV_NAME_H

#include <stdbool.h>
#include <stddef.h>

static inline bool dev_name_blank(char c)
{
    return c == ' ' || c == '\t';
}

static inline char dev_name_lower(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

/* The name without its instance number, blanks folded, lower case, into out
 * (always terminated; truncated to outsz - 1).
 *
 * Only the instance prefix of the trailing device group is dropped: the name
 * must end in "(...)", and that group must open with "<digits>- " (a blank
 * after the dash), as Windows writes it.  A number elsewhere -- in the
 * endpoint label "Radio (1- RX) (...)" or a channel count "(2-Channel ...)"
 * -- is part of the name. */
static inline void dev_name_fold(const char *in, char *out, size_t outsz)
{
    size_t o = 0;
    bool blank = false;
    if (outsz == 0)
        return;
    for (const char *p = in; *p != '\0'; p++) {
        if (dev_name_blank(*p)) {
            blank = true;
            continue;
        }
        if (blank && o > 0 && o + 1 < outsz)
            out[o++] = ' ';
        blank = false;
        if (o + 1 < outsz)
            out[o++] = dev_name_lower(*p);
    }
    out[o] = '\0';

    /* The trailing group: the '(' that matches the final ')'. */
    if (o == 0 || out[o - 1] != ')')
        return;
    size_t open = o - 1;
    int depth = 0;
    for (;;) {
        if (out[open] == ')')
            depth++;
        else if (out[open] == '(' && --depth == 0)
            break;
        if (open == 0)
            return;
        open--;
    }
    /* "(<digits>- " at its start: the instance number. */
    size_t d = open + 1;
    while (out[d] >= '0' && out[d] <= '9')
        d++;
    if (d == open + 1 || out[d] != '-' || out[d + 1] != ' ')
        return;
    size_t from = d + 2, to = open + 1;
    while ((out[to++] = out[from++]) != '\0')
        ;
}

static inline bool dev_name_same_but_instance(const char *a, const char *b)
{
    char fa[256], fb[256];
    if (!a || !b)
        return false;
    dev_name_fold(a, fa, sizeof(fa));
    dev_name_fold(b, fb, sizeof(fb));
    if (fa[0] == '\0')
        return false;
    for (size_t i = 0;; i++) {
        if (fa[i] != fb[i])
            return false;
        if (fa[i] == '\0')
            return true;
    }
}

#endif /* AUDIOIO_DEV_NAME_H */
