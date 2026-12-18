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
 */

#include "audio_fallback.h"

#include <stdio.h>
#include <string.h>

static void sanitize_error_text(char *s)
{
    if (!s)
        return;

    size_t len = 0;
    for (size_t i = 0; s[i] != '\0'; i++)
    {
        unsigned char c = (unsigned char)s[i];
        if (c == '"')
            s[i] = '\'';
        else if (c == '\\' || c == '\r' || c == '\n' || c == '\t' || c < 0x20)
            s[i] = ' ';
        len = i + 1;
    }

    while (len > 0 && s[len - 1] == ' ')
    {
        s[len - 1] = '\0';
        len--;
    }
}

static void append_str(char *dst, size_t dst_sz, size_t *pos, const char *src)
{
    if (!dst || dst_sz == 0 || !pos || !src)
        return;
    if (*pos >= dst_sz - 1)
        return;

    size_t rem = dst_sz - 1 - *pos;
    size_t slen = strlen(src);
    if (slen > rem)
        slen = rem;
    memcpy(dst + *pos, src, slen);
    *pos += slen;
    dst[*pos] = '\0';
}

bool audio_fallback_should_probe(int requested_subsys,
                                 const char *input_dev,
                                 const char *output_dev)
{
    if (requested_subsys >= 0)
        return false;
    if (input_dev && input_dev[0] != '\0')
        return false;
    if (output_dev && output_dev[0] != '\0')
        return false;
    return true;
}

int audio_fallback_select(const int *candidates, int n,
                          audio_fallback_try_fn try_fn, void *ctx,
                          audio_fallback_name_fn name_fn,
                          int *chosen_subsys,
                          char *summary, size_t summary_sz)
{
    if (chosen_subsys)
        *chosen_subsys = -1;
    if (summary && summary_sz > 0)
        summary[0] = '\0';

    if (!candidates || n <= 0 || !try_fn)
        return -1;

    size_t pos = 0;
    if (n > 1 && summary && summary_sz > 0)
        append_str(summary, summary_sz, &pos, "all audio subsystems failed: ");

    for (int i = 0; i < n; i++)
    {
        char errbuf[AUDIO_FALLBACK_ERR_MAX];
        errbuf[0] = '\0';

        int rc = try_fn(candidates[i], errbuf, sizeof(errbuf), ctx);
        if (rc == 0)
        {
            if (chosen_subsys)
                *chosen_subsys = candidates[i];
            if (summary && summary_sz > 0)
                summary[0] = '\0';
            return 0;
        }

        sanitize_error_text(errbuf);
        const char *reason = errbuf[0]
            ? errbuf
            : ((rc == -2) ? "timed out" : "failed to start");

        if (!summary || summary_sz == 0)
            continue;

        if (n == 1)
        {
            append_str(summary, summary_sz, &pos, reason);
        }
        else
        {
            const char *name = (name_fn && name_fn(candidates[i]))
                ? name_fn(candidates[i])
                : "audio";
            if (i > 0)
                append_str(summary, summary_sz, &pos, "; ");
            append_str(summary, summary_sz, &pos, name);
            append_str(summary, summary_sz, &pos, " (");
            append_str(summary, summary_sz, &pos, reason);
            append_str(summary, summary_sz, &pos, ")");
        }
    }

    if (chosen_subsys)
        *chosen_subsys = candidates[n - 1];
    return -1;
}
