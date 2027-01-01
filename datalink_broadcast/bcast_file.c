/* HERMES Modem — broadcast file transmission (RaptorQ carousel)
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * See bcast_file.h.  The frame layout here is dictated by hermes-broadcast's
 * receiver and must not drift from it.
 */

#include "bcast_file.h"
#include "bcast_modes.h"
#include "bcast_aead.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "raptorq/include/nanorq.h"
#include "raptorq/include/nanorq_io.h"

/* The station's broadcast key ([crypto] broadcast_key_file); see
 * bcast_file_set_key().  Set once at startup, before any carousel runs. */
static uint8_t s_bkey[BCAST_AEAD_KEYLEN];

/* The largest object on air: a full-size bundle, plus 41 bytes if sealed. */
#define BCAST_OBJECT_MAX_BYTES (BCAST_FILE_MAX_BYTES + BCAST_AEAD_OVERHEAD)

static bool    s_have_bkey = false;
static bool    s_bkey_required = false;

void bcast_file_set_key(const uint8_t *key, bool required)
{
    memset(s_bkey, 0, sizeof(s_bkey));
    s_have_bkey = false;
    /* required holds with no key too: then nothing is sent and nothing clear
     * is taken (#410 review: an operator who asked for encryption must not
     * silently get cleartext). */
    s_bkey_required = required;
    if (key != NULL && bcast_aead_available())
    {
        memcpy(s_bkey, key, sizeof(s_bkey));
        s_have_bkey = true;
    }
}

struct bcast_file_tx
{
    nanorq       *rq;
    struct ioctx *io;

    uint8_t  *file;        /* whole file in memory; see BCAST_FILE_MAX_BYTES */
    size_t    file_bytes;

    int       mode;
    uint32_t  frame_size;  /* every emitted frame is exactly this long */
    size_t    symbol_size; /* FIXED (BCAST_SYMBOL_SIZE_MIN), not mode-derived */
    unsigned  syms;        /* whole symbols packed into one frame            */

    int       blocks;      /* RaptorQ source blocks (sbn count) */
    uint32_t *esi;         /* next ESI per block                */

    uint8_t   config_body[BCAST_CONFIG_BODY_SIZE];  /* repeated in every frame */
    uint8_t   session_id;   /* 1..31, in the header's extension field */

    /* Carousel position.  A cycle is one symbol from each block: with the joint
     * frame there is no separate configuration frame to account for. */
    int       cycles_total;   /* 0 = endless */
    int       cycle_now;
    int       next_block;
    uint64_t  frames_sent;
    int       finished;
};

/* basename() without <libgen.h>: that header's basename() may modify its
 * argument, and the Windows build has no libgen at all. */
static const char *bundle_basename(const char *path)
{
    const char *b = path;
    for (const char *p = path; *p; p++)
        if (*p == '/' || *p == '\\')
            b = p + 1;
    return b;
}

static void set_err(char *err, size_t errlen, const char *msg)
{
    if (err && errlen)
        snprintf(err, errlen, "%s", msg);
}

uint8_t *bcast_bundle_build(const char *path, size_t *out_len,
                            char *err, size_t errlen)
{
    FILE *fp = NULL;
    uint8_t *bundle = NULL;
    long fsz;

    if (!path || !*path) { set_err(err, errlen, "no file given"); return NULL; }

    const char *name = bundle_basename(path);
    size_t namelen = strlen(name);
    if (namelen == 0)                     { set_err(err, errlen, "file has no name"); return NULL; }
    if (namelen > BCAST_BUNDLE_NAME_MAX)  { set_err(err, errlen, "file name is too long"); return NULL; }

    fp = fopen(path, "rb");
    if (!fp) { set_err(err, errlen, "cannot open file"); return NULL; }
    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); set_err(err, errlen, "cannot size file"); return NULL; }
    fsz = ftell(fp);
    rewind(fp);

    if (fsz <= 0) { fclose(fp); set_err(err, errlen, "file is empty"); return NULL; }

    size_t body   = namelen + 1 + (size_t)fsz;   /* what the size field counts */
    size_t total  = 4 + body;

    if (total > BCAST_FILE_MAX_BYTES)
    {
        char m[160];
        snprintf(m, sizeof(m),
                 "file plus its name comes to %zu bytes; the limit is %u",
                 total, BCAST_FILE_MAX_BYTES);
        fclose(fp);
        set_err(err, errlen, m);
        return NULL;
    }

    bundle = malloc(total);
    if (!bundle) { fclose(fp); set_err(err, errlen, "out of memory"); return NULL; }

    /* Explicit little-endian; see the note in bcast_file.h. */
    uint32_t sz = (uint32_t)body;
    bundle[0] = (uint8_t)(sz & 0xff);
    bundle[1] = (uint8_t)((sz >> 8) & 0xff);
    bundle[2] = (uint8_t)((sz >> 16) & 0xff);
    bundle[3] = (uint8_t)((sz >> 24) & 0xff);

    memcpy(bundle + 4, name, namelen);
    bundle[4 + namelen] = '\n';

    if (fread(bundle + 4 + namelen + 1, 1, (size_t)fsz, fp) != (size_t)fsz)
    {
        fclose(fp);
        free(bundle);
        set_err(err, errlen, "cannot read file");
        return NULL;
    }
    fclose(fp);

    if (out_len) *out_len = total;
    return bundle;
}

/* Is this a name a receiver may create a file under?  The name comes off the air, from a
 * station nobody has authenticated unless [crypto] mode = required, and becomes a path in
 * the receive directory.  Refused: a separator ('/', '\\'), the dot names, ':' (a drive
 * letter or an NTFS stream on Windows), control characters, and the Windows device names
 * (CON, NUL, COM1 ..., with or without an extension).  The name need not be NUL-terminated. */
static bool bcast_name_ok(const char *name, size_t n)
{
    if (n == 0)
        return false;
    for (size_t i = 0; i < n; i++)
    {
        unsigned char c = (unsigned char)name[i];
        if (c < 0x20 || c == 0x7f || c == '/' || c == '\\' || c == ':')
            return false;
    }
    if (name[0] == '.' && (n == 1 || (n == 2 && name[1] == '.')))
        return false;

    /* Windows device names: the part before the first '.', trailing spaces ignored. */
    size_t b = 0;
    while (b < n && name[b] != '.') b++;
    while (b > 0 && name[b - 1] == ' ') b--;
    char base[5] = {0};
    if (b == 3 || b == 4)
        for (size_t i = 0; i < b; i++)
            base[i] = (char)((name[i] >= 'a' && name[i] <= 'z') ? name[i] - 32 : name[i]);
    if (b == 3 && (!strcmp(base, "CON") || !strcmp(base, "PRN") || !strcmp(base, "AUX") ||
                   !strcmp(base, "NUL")))
        return false;
    if (b == 4 && (!strncmp(base, "COM", 3) || !strncmp(base, "LPT", 3)) &&
        base[3] >= '1' && base[3] <= '9')
        return false;
    return true;
}

uint8_t *bcast_bundle_build_mem(const char *name, const uint8_t *data, size_t len,
                                size_t *out_len, char *err, size_t errlen)
{
    if (!name || !*name)                 { set_err(err, errlen, "the file has no name"); return NULL; }
    size_t namelen = strlen(name);
    if (namelen > BCAST_BUNDLE_NAME_MAX) { set_err(err, errlen, "file name is too long"); return NULL; }
    /* What the receiver refuses (bcast_bundle_parse), refused here first. */
    if (!bcast_name_ok(name, namelen))
    {
        set_err(err, errlen, "file name must be a plain name, no path");
        return NULL;
    }
    if (!data || len == 0)               { set_err(err, errlen, "file is empty"); return NULL; }

    size_t body  = namelen + 1 + len;
    size_t total = 4 + body;
    if (total > BCAST_FILE_MAX_BYTES)
    {
        char m[160];
        snprintf(m, sizeof(m), "file plus its name comes to %zu bytes; the limit is %u",
                 total, BCAST_FILE_MAX_BYTES);
        set_err(err, errlen, m);
        return NULL;
    }
    uint8_t *bundle = malloc(total);
    if (!bundle) { set_err(err, errlen, "out of memory"); return NULL; }
    uint32_t sz = (uint32_t)body;
    bundle[0] = (uint8_t)(sz & 0xff);
    bundle[1] = (uint8_t)((sz >> 8) & 0xff);
    bundle[2] = (uint8_t)((sz >> 16) & 0xff);
    bundle[3] = (uint8_t)((sz >> 24) & 0xff);
    memcpy(bundle + 4, name, namelen);
    bundle[4 + namelen] = '\n';
    memcpy(bundle + 4 + namelen + 1, data, len);
    if (out_len) *out_len = total;
    return bundle;
}

int bcast_bundle_parse(const uint8_t *buf, size_t len,
                       char *name, size_t namelen,
                       const uint8_t **payload, size_t *payload_len)
{
    if (!buf || len < 6)   /* size field + at least one name byte + '\n' */
        return -1;

    uint32_t body = (uint32_t)buf[0] | ((uint32_t)buf[1] << 8) |
                    ((uint32_t)buf[2] << 16) | ((uint32_t)buf[3] << 24);
    if ((size_t)body + 4 != len)
        return -1;               /* truncated or over-long: not our bundle */

    /* The name runs to the first '\n'.  Bounded by the buffer, so a bundle
     * with no terminator is rejected rather than read off the end. */
    size_t n = 0;
    while (4 + n < len && buf[4 + n] != '\n')
        n++;
    if (4 + n >= len || n == 0 || n > BCAST_BUNDLE_NAME_MAX)
        return -1;

    /* Refuse anything that is not a bare filename: a receiver must never be
     * talked into writing outside its own directory. */
    if (!bcast_name_ok((const char *)buf + 4, n))
        return -1;

    if (name && namelen)
    {
        if (n + 1 > namelen) return -1;
        memcpy(name, buf + 4, n);
        name[n] = 0;
    }
    if (payload)     *payload = buf + 4 + n + 1;
    if (payload_len) *payload_len = len - (4 + n + 1);
    return 0;
}

int bcast_file_mode_frame_size(int mode)
{
    if (mode < 0 || mode > BCAST_MODE_MAX)
        return 0;
    return (int)bcast_frame_size[mode];
}

const char *bcast_file_mode_name(int mode)
{
    if (mode < 0 || mode > BCAST_MODE_MAX)
        return "";
    return bcast_mode_name[mode];
}

int bcast_file_mode_usable(int mode)
{
    int fs = bcast_file_mode_frame_size(mode);
    if (fs <= 0)
        return 0;
    /* The symbol size is fixed so that symbols are mode-independent (see
     * BCAST_SYMBOL_SIZE_MIN), so a mode is usable only if a whole symbol plus
     * its tag fits beside the fixed part of the frame.  This rejects DATAC14
     * (3 B), DATAC16 and DATAC0 (14 B) and DATAC15 (30 B) -- none can carry a
     * 41-byte symbol -- as well as anything that used to squeeze in a symbol
     * of a few bytes and could therefore never interoperate with another
     * mode's frames. */
    return bcast_syms_per_frame((size_t)fs, BCAST_SYMBOL_SIZE_MIN) >= 1;
}

/** @brief Whole symbols a mode's frame carries at the fixed symbol size. */
int bcast_file_mode_symbols(int mode)
{
    int fs = bcast_file_mode_frame_size(mode);
    if (fs <= 0)
        return 0;
    return (int)bcast_syms_per_frame((size_t)fs, BCAST_SYMBOL_SIZE_MIN);
}

static bcast_file_tx_t *tx_open_bundle(uint8_t *bundle, size_t bundle_len, int mode,
                                       int cycles, int session_id, char *err, size_t errlen);
static bool tx_mode_ok(int mode, char *err, size_t errlen);

bcast_file_tx_t *bcast_file_tx_open(const char *path, int mode, int cycles,
                                    int session_id, char *err, size_t errlen)
{
    if (!path || !*path) { set_err(err, errlen, "no file given"); return NULL; }
    if (cycles < 0)      { set_err(err, errlen, "cycles cannot be negative"); return NULL; }
    if (!tx_mode_ok(mode, err, errlen))
        return NULL;

    /* What goes over the air is the BUNDLE -- the file with its name -- not the
     * bare file, so the receiver can write it back under the right name. */
    size_t bundle_len = 0;
    uint8_t *bundle = bcast_bundle_build(path, &bundle_len, err, errlen);
    if (!bundle)
        return NULL;
    return tx_open_bundle(bundle, bundle_len, mode, cycles, session_id, err, errlen);
}

bcast_file_tx_t *bcast_file_tx_open_mem(const char *name, const uint8_t *data, size_t len,
                                        int mode, int cycles, int session_id,
                                        char *err, size_t errlen)
{
    if (cycles < 0) { set_err(err, errlen, "cycles cannot be negative"); return NULL; }
    if (!tx_mode_ok(mode, err, errlen))
        return NULL;
    size_t bundle_len = 0;
    uint8_t *bundle = bcast_bundle_build_mem(name, data, len, &bundle_len, err, errlen);
    if (!bundle)
        return NULL;
    return tx_open_bundle(bundle, bundle_len, mode, cycles, session_id, err, errlen);
}

static bool tx_mode_ok(int mode, char *err, size_t errlen)
{
    if (!bcast_file_mode_usable(mode))
    {
        char m[128];
        int fs = bcast_file_mode_frame_size(mode);
        if (fs == 0)
            snprintf(m, sizeof(m), "mode %d does not exist (valid range 0..%d)",
                     mode, BCAST_MODE_MAX);
        else
            snprintf(m, sizeof(m),
                     "mode %d carries only %d bytes per frame; broadcast needs "
                     "%d (a %d-byte symbol plus %d of framing)",
                     mode, fs,
                     (int)(BCAST_FRAME_OVERHEAD + BCAST_SYMBOL_SIZE_MIN),
                     (int)BCAST_SYMBOL_SIZE_MIN, (int)BCAST_FRAME_OVERHEAD);
        set_err(err, errlen, m);
        return false;
    }
    return true;
}

/* The carousel over a built bundle, which it takes and frees. */
static bcast_file_tx_t *tx_open_bundle(uint8_t *bundle, size_t bundle_len, int mode,
                                       int cycles, int session_id, char *err, size_t errlen)
{
    if (s_bkey_required && !s_have_bkey)
    {
        free(bundle);
        set_err(err, errlen, "[crypto] mode is required and there is no broadcast key: "
                             "the file is not sent in the clear");
        return NULL;
    }
    /* With a broadcast key, seal the whole bundle ONCE, before RaptorQ: the
     * 41 bytes are paid per object, not per symbol (bcast_aead.h). */
    if (s_have_bkey)
    {
        size_t cap = bundle_len + BCAST_AEAD_OVERHEAD;
        uint8_t *sealed = malloc(cap);
        size_t n = sealed ? bcast_aead_seal(s_bkey, bundle, bundle_len, sealed, cap) : 0;

        free(bundle);
        if (n == 0)
        {
            free(sealed);
            set_err(err, errlen, "could not encrypt the file for broadcast");
            return NULL;
        }
        bundle = sealed;
        bundle_len = n;
    }

    bcast_file_tx_t *tx = calloc(1, sizeof(*tx));
    if (!tx) { free(bundle); set_err(err, errlen, "out of memory"); return NULL; }

    tx->file       = bundle;
    tx->file_bytes = bundle_len;

    tx->mode         = mode;
    tx->frame_size   = (uint32_t)bcast_file_mode_frame_size(mode);
    tx->symbol_size  = BCAST_SYMBOL_SIZE_MIN;
    tx->syms         = bcast_syms_per_frame(tx->frame_size, tx->symbol_size);
    tx->cycles_total = cycles;
    tx->next_block   = 0;

    /* Read-only memory context: no mmap, so this works on Windows too, and the
     * file is capped small enough that holding it is cheap. */
    tx->io = ioctx_from_mem_ro(tx->file, tx->file_bytes);
    if (!tx->io) { set_err(err, errlen, "cannot wrap file"); bcast_file_tx_close(tx); return NULL; }

    /* ONE source block wherever it fits.
     *
     * RaptorQ partitions into Z source blocks and codes each independently, so
     * a symbol for one block does nothing for another.  nanorq defaults to
     * Z=16, which costs twice over:
     *
     *   - the fountain's overhead is paid PER BLOCK, so 16 blocks need ~5-17%
     *     more frames than one does for the same file (measured across modes 0,
     *     1 and 10 at 1.44 MB), and
     *   - a loss pattern that happens to be periodic in the carousel starves
     *     one block completely, and no amount of further transmission recovers
     *     it.  With Z=1 there is no such pattern: any K+e symbols decode.
     *
     * Decode cost is essentially unchanged (0.04s vs 0.04s at 1.44 MB), so this
     * is a straight win where it is legal.  It is not always legal: a block
     * holds at most K_max symbols, so a tiny symbol size on a large file needs
     * more than one.  Fall back to the SMALLEST legal Z rather than nanorq's
     * default 16, which keeps the per-block overhead as low as the constraint
     * allows. */
    {
        const uint16_t k_max = 56403;   /* RFC 6330 */
        size_t kt = (tx->file_bytes + tx->symbol_size - 1) / tx->symbol_size;
        size_t z  = (kt + k_max - 1) / k_max;
        if (z < 1) z = 1;
        if (z > 256) z = 256;           /* Z_max */
        tx->rq = nanorq_encoder_new_ex(tx->file_bytes, (uint16_t)tx->symbol_size,
                                       0, (uint16_t)z, 1);
        /* If the explicit choice is refused for any reason, let nanorq pick:
         * a working transfer beats an optimal one that will not start. */
        if (!tx->rq)
            tx->rq = nanorq_encoder_new(tx->file_bytes, tx->symbol_size, 1);
    }
    if (!tx->rq) { set_err(err, errlen, "cannot initialise RaptorQ encoder"); bcast_file_tx_close(tx); return NULL; }

    nanorq_set_max_esi(tx->rq, BCAST_MAX_ESI);

    tx->blocks      = nanorq_blocks(tx->rq);
    tx->symbol_size = nanorq_symbol_size(tx->rq);
    if (tx->blocks <= 0) { set_err(err, errlen, "RaptorQ produced no blocks"); bcast_file_tx_close(tx); return NULL; }

    tx->esi = calloc((size_t)tx->blocks, sizeof(*tx->esi));
    if (!tx->esi) { set_err(err, errlen, "out of memory"); bcast_file_tx_close(tx); return NULL; }

    for (int b = 0; b < tx->blocks; b++)
        nanorq_generate_symbols(tx->rq, b, tx->io);

    /* The reduced OTI, carried in EVERY frame so a receiver can begin on
     * whichever one it happens to hear first. */
    memset(tx->config_body, 0, sizeof(tx->config_body));
    nanorq_oti_common_reduced(tx->rq, tx->config_body);
    nanorq_oti_scheme_specific_align1(tx->rq, tx->config_body + 5);

    /* Per-file id in the header's 5-bit extension field, so a receiver can tell
     * a new file from the one it just finished.  Never 0: the daemon treats 0
     * as "no session". */
    if (session_id > 0)
        tx->session_id = (uint8_t)(session_id & BCAST_FRAME_EXT_MASK);
    if (tx->session_id == 0)
        tx->session_id = (uint8_t)(1 + (rand() % (int)BCAST_FRAME_EXT_MASK));

    return tx;
}

int bcast_file_tx_next(bcast_file_tx_t *tx, uint8_t *buf, size_t buflen)
{
    if (!tx || !buf) return -1;
    if (tx->finished)  return 0;
    if (buflen < tx->frame_size) return -1;

    int sbn = tx->next_block;
    uint32_t esi = tx->esi[sbn];
    unsigned n = tx->syms;

    if (n == 0)
        return -1;

    /* Do not let a frame's ESI run straddle the 16-bit ceiling: the tag only
     * describes a base, so every symbol in the frame must be inside the range
     * the receiver can reconstruct.  Short the run rather than wrap. */
    if (esi + n - 1 > BCAST_MAX_ESI)
    {
        if (esi > BCAST_MAX_ESI)
        {
            tx->finished = 1;
            return 0;
        }
        n = (unsigned)(BCAST_MAX_ESI - esi + 1);
    }

    /* One self-describing frame: header, config body, one tag, then `n`
     * symbols of the FIXED size, carrying consecutive ESIs of this block.  The
     * single tag names the first; the receiver derives the rest by counting,
     * which is why they have to be consecutive and from one block. */
    memset(buf, 0, tx->frame_size);
    for (unsigned i = 0; i < n; i++)
    {
        uint8_t *dst = buf + BCAST_FRAME_OVERHEAD + (size_t)i * tx->symbol_size;
        if (nanorq_encode(tx->rq, dst, esi + i, (uint8_t)sbn, tx->io)
                != tx->symbol_size)
            return -1;
    }

    memcpy(buf + 1, tx->config_body, BCAST_CONFIG_BODY_SIZE);
    nanorq_tag_reduced((uint8_t)sbn, esi, buf + 1 + BCAST_CONFIG_BODY_SIZE);
    bcast_write_frame_header(buf, BCAST_PACKET_RQ_CONFIG, tx->session_id);

    tx->esi[sbn] += n;
    tx->frames_sent++;

    /* Advance the carousel. */
    tx->next_block++;
    if (tx->next_block >= tx->blocks)
    {
        tx->next_block = 0;
        tx->cycle_now++;
        if (tx->cycles_total > 0 && tx->cycle_now >= tx->cycles_total)
            tx->finished = 1;
    }

    /* The reduced tag only has 16 bits of ESI.  Running past that would wrap
     * and start re-sending symbols the receiver already rejected as duplicates,
     * so stop instead of silently going in circles. */
    if (tx->esi[sbn] > BCAST_MAX_ESI)
        tx->finished = 1;

    return (int)tx->frame_size;
}

size_t bcast_file_tx_symbol_size(const bcast_file_tx_t *tx)
{
    return tx ? tx->symbol_size : 0;
}

int bcast_file_tx_frame_size(const bcast_file_tx_t *tx)
{
    return tx ? (int)tx->frame_size : 0;
}

void bcast_file_tx_stats(const bcast_file_tx_t *tx, int *cycle_now,
                         int *cycles_total, uint64_t *frames_sent)
{
    if (!tx) return;
    if (cycle_now)    *cycle_now    = tx->cycle_now;
    if (cycles_total) *cycles_total = tx->cycles_total;
    if (frames_sent)  *frames_sent  = tx->frames_sent;
}

void bcast_file_tx_source(const bcast_file_tx_t *tx, size_t *file_bytes, int *blocks)
{
    if (!tx) return;
    if (file_bytes) *file_bytes = tx->file_bytes;
    if (blocks)     *blocks     = tx->blocks;
}

void bcast_file_tx_close(bcast_file_tx_t *tx)
{
    if (!tx) return;
    if (tx->rq) nanorq_free(tx->rq);
    if (tx->io) tx->io->destroy(tx->io);
    free(tx->esi);
    free(tx->file);
    free(tx);
}

/* ======================================================================
 * Receiving
 * ====================================================================== */

struct bcast_file_rx
{
    int       mode;
    uint32_t  frame_size;
    size_t    symbol_size;   /* FIXED, so symbols are mode-independent */
    uint64_t  oti_common;    /* the OTI the running decoder was built with, so */
    uint32_t  oti_scheme;    /* a mode change under one session id is caught   */
    char      dir[512];

    nanorq       *rq;
    struct ioctx *io;
    char      tmp_path[600];      /* decode target, renamed once complete */
    int       session;            /* -1 = no session yet */
    int       last_done_session;  /* ignore a repeat of what we just finished */
    uint64_t  symbols;
    size_t    expect_bytes;

    char      last_path[600];
    char      last_name[BCAST_BUNDLE_NAME_MAX + 8];   /* room for a ".NNN" after the longest name */
    bool      last_encrypted;   /* the last file arrived sealed with our key */
    char      err[192];
};

static void rx_reset(bcast_file_rx_t *rx)
{
    if (rx->rq) { nanorq_free(rx->rq); rx->rq = NULL; }
    if (rx->io) { rx->io->destroy(rx->io); rx->io = NULL; }
    rx->session = -1;
    rx->symbols = 0;
    rx->expect_bytes = 0;
    if (rx->tmp_path[0]) remove(rx->tmp_path);
}

bcast_file_rx_t *bcast_file_rx_open(int mode, const char *dir,
                                    char *err, size_t errlen)
{
    if (!bcast_file_mode_usable(mode))
    {
        set_err(err, errlen, "mode cannot carry broadcast");
        return NULL;
    }
    if (!dir || !*dir) { set_err(err, errlen, "no directory given"); return NULL; }

    bcast_file_rx_t *rx = calloc(1, sizeof(*rx));
    if (!rx) { set_err(err, errlen, "out of memory"); return NULL; }

    rx->mode        = mode;
    rx->frame_size  = (uint32_t)bcast_file_mode_frame_size(mode);
    rx->symbol_size = BCAST_SYMBOL_SIZE_MIN;
    rx->session     = -1;
    rx->last_done_session = -1;
    snprintf(rx->dir, sizeof(rx->dir), "%s", dir);
    snprintf(rx->tmp_path, sizeof(rx->tmp_path), "%s/.bcast_partial.tmp", dir);
    return rx;
}

/* Reassemble the standard OTI words from the reduced bytes every frame carries.
 * Mirrors hermes-broadcast's daemon so the two interoperate. */
static uint64_t rx_common(const uint8_t *f)
{
    uint64_t c = 0;
    c |= (uint64_t)(f[1] & 0xff) << 24;
    c |= (uint64_t)(f[2] & 0xff) << 32;
    c |= (uint64_t)(f[3] & 0xff) << 40;
    c |= (uint64_t)(f[4] & 0xff);
    c |= (uint64_t)(f[5] & 0xff) << 8;
    return c;
}
static uint32_t rx_scheme(const uint8_t *f)
{
    uint32_t s = 0;
    s |= (uint32_t)(f[6] & 0xff) << 24;
    s |= (uint32_t)(f[7] & 0xff) << 8;
    s |= (uint32_t)(f[8] & 0xff) << 16;
    s |= 1;                       /* Al, not transmitted */
    return s;
}

bcast_rx_result_t bcast_file_rx_frame(bcast_file_rx_t *rx,
                                      const uint8_t *frame, size_t len)
{
    if (!rx || !frame) return BCAST_RX_ERROR;

    /* Anything that is not exactly one of our frames is somebody else's
     * traffic on the broadcast plane -- chat, KISS from another client -- and
     * must be passed over silently rather than treated as corruption.
     *
     * This is also the gate that confines a receive to ONE mode.  Relaxing it
     * to "any usable mode's frame size" is this side's half of interleaving;
     * the other half is modem.c -- its single broadcast_frame_size filter, and
     * pointing the two rx workers of the dual receiver at the two interleaved
     * modes.  See bcast_modes.h. */
    if (len != rx->frame_size) return BCAST_RX_IGNORED;
    if (((frame[0] >> BCAST_PACKET_TYPE_SHIFT) & BCAST_PACKET_TYPE_MASK)
            != BCAST_PACKET_RQ_CONFIG)
        return BCAST_RX_IGNORED;

    int session = frame[0] & BCAST_FRAME_EXT_MASK;
    if (session == 0) return BCAST_RX_IGNORED;

    /* The header byte alone is NOT enough to claim a frame.
     *
     * Its top three bits are 3 for any byte in 0x60..0x7F, which is backtick
     * and every lowercase letter -- so a broadcast chat line that happens to be
     * exactly one frame long and starts with a lowercase letter looks like one
     * of ours, header and session id and all.  Claiming it would swallow the
     * message (chat would never see it) and reset a decode in progress.
     *
     * So check that the frame's own OTI describes a transfer that could
     * actually be one of ours: the declared symbol size must be exactly our
     * fixed T, and the declared object length must be sane.  Text would have
     * to encode T-1 in two specific bytes by accident, which is a 1-in-65536
     * coincidence on top of the header, and then survive the length check as
     * well. */
    {
        uint32_t f_len = (uint32_t)frame[1] | ((uint32_t)frame[2] << 8) |
                         ((uint32_t)frame[3] << 16);
        uint32_t t_dec = ((uint32_t)frame[4] | ((uint32_t)frame[5] << 8)) + 1;
        /* T is fixed now, so this no longer says "did this arrive on my
         * mode" -- it says "is this one of ours at all".  Mode-matching is
         * still enforced, by the frame-size gate at the top of this function;
         * see bcast_modes.h on why interleaving is not yet reachable. */
        if (t_dec != (uint32_t)rx->symbol_size)
            return BCAST_RX_IGNORED;
        if (f_len == 0 || f_len > BCAST_OBJECT_MAX_BYTES)
            return BCAST_RX_IGNORED;
    }

    /* The sender keeps transmitting after we have finished; do not start the
     * same file over again. */
    if (session == rx->last_done_session && rx->session < 0)
        return BCAST_RX_IGNORED;

    if (rx->session >= 0 && session != rx->session)
        rx_reset(rx);             /* a different file began */

    /* ...and when the OTI changes under the SAME session id.  A mode change is
     * a full RaptorQ reset (the symbol run and block layout are re-derived), and
     * the sender signals it by starting a new session -- but a random 1..31
     * session id collides one time in 31.  Without this the new encoding's
     * symbols would be fed to a decoder built for the old OTI, which is
     * undetectable garbage rather than a clean restart. */
    if (rx->session >= 0 &&
        (rx_common(frame) != rx->oti_common || rx_scheme(frame) != rx->oti_scheme))
        rx_reset(rx);

    if (rx->session < 0)
    {
        uint64_t common = rx_common(frame);
        uint32_t scheme = rx_scheme(frame);
        rx->rq = nanorq_decoder_new(common, scheme);
        if (!rx->rq)
        {
            snprintf(rx->err, sizeof(rx->err), "frame carried an unusable OTI");
            return BCAST_RX_ERROR;
        }
        rx->expect_bytes = nanorq_transfer_length(rx->rq);
        if (rx->expect_bytes == 0 || rx->expect_bytes > BCAST_OBJECT_MAX_BYTES)
        {
            snprintf(rx->err, sizeof(rx->err), "announced size %zu is out of range",
                     rx->expect_bytes);
            rx_reset(rx);
            return BCAST_RX_ERROR;
        }
        rx->io = ioctx_from_file(rx->tmp_path, 0);
        if (!rx->io)
        {
            snprintf(rx->err, sizeof(rx->err), "cannot write into the download directory");
            rx_reset(rx);
            return BCAST_RX_ERROR;
        }
        rx->session    = session;
        rx->symbols    = 0;
        rx->oti_common = common;
        rx->oti_scheme = scheme;
    }

    /* How many symbols this frame carries, derived from the length of the
     * frame we actually decoded rather than from rx->mode.  Today the gate at
     * the top means len is always rx->frame_size, so the two agree; deriving
     * it from the frame is what lets an interleaved carousel work later
     * without touching this arithmetic. */
    const unsigned n = bcast_syms_per_frame(len, rx->symbol_size);
    if (n == 0)
        return BCAST_RX_IGNORED;

    const uint8_t *tagp = frame + 1 + BCAST_CONFIG_BODY_SIZE;
    uint32_t tag = ((uint32_t)tagp[0] << 24) | tagp[1] | ((uint32_t)tagp[2] << 8);
    const uint32_t sbn_bits = tag & 0xFF000000u;
    const uint32_t esi_base = tag & 0x00FFFFFFu;

    for (unsigned i = 0; i < n; i++)
    {
        /* Consecutive ESIs of one block, so the tag advances by one per symbol.
         * Stop at the ceiling rather than carrying into the sbn field, which
         * would silently attribute a symbol to a different block. */
        if (esi_base + i > BCAST_MAX_ESI)
            break;
        nanorq_decoder_add_symbol(rx->rq,
            (void *)(frame + BCAST_FRAME_OVERHEAD + (size_t)i * rx->symbol_size),
            sbn_bits | (esi_base + i), rx->io);
        rx->symbols++;
    }

    int blocks = nanorq_blocks(rx->rq);
    for (int b = 0; b < blocks; b++)
        if (!nanorq_repair_block(rx->rq, rx->io, b))
            return BCAST_RX_PROGRESS;

    /* Complete: flush, read the bundle back, and unwrap it. */
    rx->io->destroy(rx->io);
    rx->io = NULL;

    uint8_t *buf = malloc(rx->expect_bytes);
    FILE *fp = buf ? fopen(rx->tmp_path, "rb") : NULL;
    size_t got = fp ? fread(buf, 1, rx->expect_bytes, fp) : 0;
    if (fp) fclose(fp);

    bcast_rx_result_t out = BCAST_RX_ERROR;
    char name[BCAST_BUNDLE_NAME_MAX + 1] = {0};
    const uint8_t *payload = NULL;
    size_t payload_len = 0;

    rx->last_encrypted = false;
    if (got == rx->expect_bytes && s_have_bkey)
    {
        /* Try the key only on an object that names it; anything else is a
         * clear object and is handled exactly as before (bcast_aead.h). */
        uint8_t *plain = malloc(got);
        size_t plain_len = 0;

        if (plain && bcast_aead_open(s_bkey, buf, got, plain, got, &plain_len))
        {
            free(buf);
            buf = plain;
            got = plain_len;
            rx->last_encrypted = true;
        }
        else
            free(plain);
    }

    if (s_bkey_required && !rx->last_encrypted && got == rx->expect_bytes)
        /* Not sealed with this station's key, or no key here at all: in
         * required mode it is not taken, as ARQ's required mode never
         * delivers a clear byte; the error tells the UI why (#410 review). */
        snprintf(rx->err, sizeof(rx->err),
                 "a file not encrypted with this station's broadcast key was dropped "
                 "([crypto] mode = required)");
    else if (got == 0 || (!rx->last_encrypted && got != rx->expect_bytes))
        snprintf(rx->err, sizeof(rx->err), "decoded file could not be read back");
    else
    {
        if (bcast_bundle_parse(buf, got, name, sizeof(name), &payload, &payload_len) != 0)
        {
            /* Not one of our bundles.  hermes-broadcast's broadcast_daemon
             * transmits the bare file, and so may anything else on the air --
             * the bundle is OUR convention for carrying a name, not part of
             * the RaptorQ protocol.  The decode succeeded, so the data is
             * good; throwing it away because it lacks our wrapper would be
             * losing a file we already have.  Save it under a timestamped
             * name, which is what the daemon does with what it receives. */
            time_t now = time(NULL);
            struct tm tmv;
#ifdef _WIN32
            struct tm *tp = localtime(&now);
            if (tp) tmv = *tp; else memset(&tmv, 0, sizeof(tmv));
#else
            localtime_r(&now, &tmv);
#endif
            strftime(name, sizeof(name), "broadcast_%Y%m%d_%H%M%S.bin", &tmv);
            payload     = buf;
            payload_len = got;
        }

        /* A file already under this name stays: the name came off the air, and a later
         * transmission of the same one must not replace what was received before.  The
         * newcomer gets ".1", ".2" ... after its name. */
        char path[600];
        snprintf(path, sizeof(path), "%s/%s", rx->dir, name);
        for (int k = 1; k < 1000; k++)
        {
            FILE *ex = fopen(path, "rb");
            if (!ex)
                break;
            fclose(ex);
            int pl = snprintf(path, sizeof(path), "%s/%s.%d", rx->dir, name, k);
            if (pl >= (int)sizeof(path))
                break;
        }
        FILE *of = fopen(path, "wb");
        if (!of)
            snprintf(rx->err, sizeof(rx->err), "cannot create the output file");
        else
        {
            size_t w = fwrite(payload, 1, payload_len, of);
            fclose(of);
            if (w != payload_len)
                snprintf(rx->err, sizeof(rx->err), "short write to the output file");
            else
            {
                snprintf(rx->last_path, sizeof(rx->last_path), "%s", path);
                const char *slash = strrchr(path, '/');
                snprintf(rx->last_name, sizeof(rx->last_name), "%.*s", (int)sizeof(rx->last_name) - 1,
                         slash ? slash + 1 : path);
                out = BCAST_RX_COMPLETE;
            }
        }
    }

    free(buf);
    rx->last_done_session = rx->session;
    rx_reset(rx);
    return out;
}

const char *bcast_file_rx_last_path(const bcast_file_rx_t *rx)
{ return rx ? rx->last_path : ""; }
const char *bcast_file_rx_last_name(const bcast_file_rx_t *rx)
{ return rx ? rx->last_name : ""; }
bool bcast_file_rx_last_encrypted(const bcast_file_rx_t *rx)
{ return rx ? rx->last_encrypted : false; }
const char *bcast_file_rx_error(const bcast_file_rx_t *rx)
{ return rx ? rx->err : ""; }

void bcast_file_rx_stats(const bcast_file_rx_t *rx, uint64_t *symbols,
                         size_t *expect_bytes)
{
    if (!rx) return;
    if (symbols)      *symbols      = rx->symbols;
    if (expect_bytes) *expect_bytes = rx->expect_bytes;
}

void bcast_file_rx_close(bcast_file_rx_t *rx)
{
    if (!rx) return;
    rx_reset(rx);
    free(rx);
}
