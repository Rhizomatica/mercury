/* Automatic local audio subsystem probing and fallback selection.
 *
 * Copyright (C) 2026 Rhizomatica
 *
 * This is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 3, or (at your option)
 * any later version.
 *
 * This software is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * ---------------------------------------------------------------------------
 *
 * Kept independent of ffaudio/OS headers so startup fallback selection and
 * combined failure reporting can be unit-tested on any host.
 */

#ifndef AUDIO_FALLBACK_H
#define AUDIO_FALLBACK_H

#include <stdbool.h>
#include <stddef.h>

/* Size of the per-candidate error buffer handed to try_fn: matches the
 * 256-byte health reasons audioio.c keeps, so a backend's reason reaches
 * the summary uncut. */
#define AUDIO_FALLBACK_ERR_MAX 256

typedef int (*audio_fallback_try_fn)(int subsys, char *errbuf, size_t errsz, void *ctx);
typedef const char *(*audio_fallback_name_fn)(int subsys);

/* True when startup should probe across compiled-in local audio backends:
 * sound_system is auto (< 0) and neither capture nor playback device is
 * explicitly configured (device ids are subsystem-specific). */
bool audio_fallback_should_probe(int requested_subsys,
                                 const char *input_dev,
                                 const char *output_dev);

/* Try candidates[0..n-1] in order until try_fn returns 0.
 *
 * On success: sets *chosen_subsys to the winning candidate, clears summary,
 * and returns 0.
 * On failure (all candidates failed or invalid arguments): sets *chosen_subsys
 * to the last tried candidate (or -1 if n <= 0), formats a concise summary
 * into summary (JSON-safe: no quotes, backslashes, or newlines), and returns
 * -1. */
int audio_fallback_select(const int *candidates, int n,
                          audio_fallback_try_fn try_fn, void *ctx,
                          audio_fallback_name_fn name_fn,
                          int *chosen_subsys,
                          char *summary, size_t summary_sz);

#endif /* AUDIO_FALLBACK_H */
