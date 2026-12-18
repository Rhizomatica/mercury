/* Pure audio device resolution helpers (host-independent, unit-tested).
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "device_resolve.h"
#include "audioio.h"
#include "dev_name.h"

#include <ctype.h>
#include <stdbool.h>
#include <stdio.h>

int audio_match_windows_instances(int audio_subsys, const char *saved_name,
                                  const char names[][AUDIO_DEV_STR_MAX], int count,
                                  int *hit)
{
    /* On other backends, "1- " and "2- " can identify different radios. */
    if (audio_subsys != AUDIO_SUBSYSTEM_WASAPI && audio_subsys != AUDIO_SUBSYSTEM_DSOUND)
        return 0;

    int hits = 0;
    for (int i = 0; i < count; i++) {
        if (dev_name_same_but_instance(saved_name, names[i])) {
            *hit = i;
            hits++;
        }
    }
    return hits;
}

static bool str_ieq(const char *a, const char *b)
{
    if (!a || !b)
        return false;
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b))
            return false;
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

audio_resolve_result_t audio_resolve_reused_alsa_index(
    const char *dev_id,
    const char *current_name,
    const char *saved_name,
    const char (*ids)[AUDIO_DEV_STR_MAX],
    const char (*names)[AUDIO_DEV_STR_MAX],
    int n,
    char *out_id,
    size_t out_id_sz,
    int *out_match_count)
{
    if (out_match_count)
        *out_match_count = 0;

    if (out_id && out_id_sz > 0)
        snprintf(out_id, out_id_sz, "%s", dev_id ? dev_id : "");

    if (!saved_name || !saved_name[0] || str_ieq(saved_name, current_name))
        return AUDIO_RESOLVE_OK;

    int hit = -1;
    int hits = 0;
    if (ids && names && n > 0) {
        for (int i = 0; i < n; i++) {
            if (str_ieq(saved_name, names[i])) {
                if (hits == 0)
                    hit = i;
                hits++;
            }
        }
    }

    if (out_match_count)
        *out_match_count = hits;

    if (hits == 1) {
        if (out_id && out_id_sz > 0)
            snprintf(out_id, out_id_sz, "%s", ids[hit]);
        return AUDIO_RESOLVE_OK;
    }

    return (hits > 1) ? AUDIO_RESOLVE_MISMATCH_AMBIGUOUS
                      : AUDIO_RESOLVE_MISMATCH_NONE;
}
