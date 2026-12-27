/* Pure audio device resolution helpers (host-independent, unit-tested).
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#pragma once

#include <stddef.h>
#include "audio_dev_limits.h"

/* Only after zero exact matches. Return the number of Windows endpoints
 * matching after instance renumbering. Use *hit only for a unique match. */
int audio_match_windows_instances(int audio_subsys, const char *saved_name,
                                  const char names[][AUDIO_DEV_STR_MAX], int count,
                                  int *hit);

typedef enum {
    /* Device is safe to open: either unchanged (matches saved_name or no
     * saved_name was stored) or uniquely re-matched to a new ALSA index. */
    AUDIO_RESOLVE_OK = 0,
    /* The configured ALSA index is now occupied by a different card and zero
     * enumerated devices match saved_name.  Caller must NOT open dev_id. */
    AUDIO_RESOLVE_MISMATCH_NONE,
    /* The configured ALSA index is now occupied by a different card and two
     * or more enumerated devices match saved_name.  Caller must NOT open
     * dev_id or guess between candidates. */
    AUDIO_RESOLVE_MISMATCH_AMBIGUOUS
} audio_resolve_result_t;

/* Resolve an ALSA device id (`dev_id`) that is still present in the enumerated
 * list (`ids`/`names`, length `n`), currently named `current_name`, against a
 * previously saved friendly name (`saved_name`).
 *
 * - Writes the chosen id into `out_id` (always NUL-terminated when out_id_sz>0).
 * - On AUDIO_RESOLVE_MISMATCH_NONE / AUDIO_RESOLVE_MISMATCH_AMBIGUOUS, keeps
 *   `out_id` equal to `dev_id` (never clears to "" / default) so callers can
 *   preserve the configured id while refusing to open the mismatched card.
 * - If `out_match_count` is non-NULL, receives the number of exact
 *   case-insensitive matches for `saved_name` when a re-match was attempted. */
audio_resolve_result_t audio_resolve_reused_alsa_index(
    const char *dev_id,
    const char *current_name,
    const char *saved_name,
    const char (*ids)[AUDIO_DEV_STR_MAX],
    const char (*names)[AUDIO_DEV_STR_MAX],
    int n,
    char *out_id,
    size_t out_id_sz,
    int *out_match_count);
