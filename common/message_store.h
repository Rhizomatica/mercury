/* Mercury Modem — persistent message store
 *
 * Stores the chat messages exchanged over the ARQ and broadcast links so they
 * survive application restarts.  Messages are appended to a JSONL file and
 * kept in a bounded in-memory ring for retrieval (e.g. the HISTORY TNC command).
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef MESSAGE_STORE_H_
#define MESSAGE_STORE_H_

#include <stddef.h>
#include <stdint.h>

/* Message plane — which link the message travelled on. */
#define MSG_PLANE_ARQ   "arq"
#define MSG_PLANE_BCAST "bcast"

/* Message direction. */
#define MSG_DIR_RX      "rx"
#define MSG_DIR_TX      "tx"

/* Default in-memory capacity (also caps how many recent messages are returned
 * by msg_store_get()/HISTORY).  Overridden by [store] max_messages. */
#define MSG_STORE_DEFAULT_MAX_LINES 500

/**
 * @brief Initialise the message store.
 *
 * Opens (or creates) the JSONL file and loads existing messages into the
 * in-memory ring.  A record that is not complete JSON (cut off by a crash or
 * power loss) is not loaded, and is moved to "<path>.bad" when the file is next
 * rewritten.  The file is not rewritten after a read error, or when nothing in
 * it is a message.  Calling again after a previous successful init first shuts
 * the store down.
 *
 * @param path      JSONL file path.  NULL or "" selects the platform default
 *                  data-directory path (messages.jsonl).
 * @param max_lines In-memory ring capacity (<= 0 uses the default).
 * @return 0 on success, -1 on failure (store is left disabled).
 */
int  msg_store_init(const char *path, int max_lines);

/**
 * @brief Flush and close the store.  Safe to call when not initialised.
 */
void msg_store_shutdown(void);

/**
 * @brief Feed raw bytes from one direction of one plane.
 *
 * Bytes are buffered and split on newlines; each complete line that is
 * printable text is stored.  Binary data (e.g. file transfers or AX.25
 * frames) contains control bytes and is filtered out.
 *
 * @param plane MSG_PLANE_ARQ or MSG_PLANE_BCAST.
 * @param dir   MSG_DIR_RX or MSG_DIR_TX.
 * @param peer  Peer callsign (may be NULL or "" if unknown).
 * @param data  Raw bytes (need not be NUL-terminated).
 * @param len   Number of bytes.
 */
void msg_store_feed(const char *plane, const char *dir, const char *peer,
                    const uint8_t *data, size_t len);

/**
 * @brief Store one complete text message directly (no newline splitting).
 *
 * The text is stored verbatim (trailing newline stripped) if it is printable
 * and non-empty.
 */
void msg_store_append(const char *plane, const char *dir, const char *peer,
                      const char *text);

/**
 * @brief Reset the partial-line buffer for one plane/direction.
 *
 * msg_store_feed() assembles newline-delimited lines across calls, so a message
 * that ended without a trailing newline is held until the next feed.  Call this
 * on session/client boundaries so that residue is discarded instead of being
 * glued onto the first message of the next session.
 *
 * @param plane MSG_PLANE_ARQ or MSG_PLANE_BCAST.
 * @param dir   MSG_DIR_RX or MSG_DIR_TX.
 */
void msg_store_reset(const char *plane, const char *dir);

/**
 * @brief Number of messages currently in the in-memory ring.
 */
size_t msg_store_count(void);

/**
 * @brief Copy one stored message out as a JSONL line (no trailing newline).
 *
 * Messages are indexed oldest-first: index 0 is the oldest, count-1 the
 * newest.  The JSON is compact (single line).
 *
 * @param index   Message index (0 .. msg_store_count()-1).
 * @param buf     Output buffer.
 * @param buf_cap Output buffer capacity (including room for a NUL).
 * @return Bytes written (excluding NUL), or 0 if index is out of range.
 */
size_t msg_store_get(size_t index, char *buf, size_t buf_cap);

/**
 * @brief Snapshot the whole ring (oldest first) as newline-terminated JSONL.
 *
 * One lock acquisition yields a consistent view, so *count_out and *len_out
 * always agree — unlike iterating msg_store_count()/msg_store_get(), which can
 * race a concurrent append and see the ring roll between calls.
 *
 * @param count_out Receives the number of lines (may be NULL).
 * @param len_out   Receives the buffer length excluding the NUL (may be NULL).
 * @return A newly-allocated buffer the caller must free(), or NULL if the ring
 *         is empty or allocation failed (then the out-params are set to 0).
 */
char *msg_store_snapshot(size_t *count_out, size_t *len_out);

/**
 * @brief The messages after a cursor, oldest first, as newline-terminated JSONL.
 *
 * Every stored message has a "seq": 1, 2, 3, ... in the order stored, never
 * reused, and kept across restarts (it goes on from the file's).  A client
 * keeps the last one it took and asks for what came after.  A cursor older
 * than the ring starts at the oldest message still held.
 *
 * @param after_seq  0 for everything held.
 * @param out        receives whole lines only; what does not fit comes next call.
 * @param last_seq   receives the seq of the last line copied (after_seq if none).
 * @return bytes written (excluding the NUL).
 */
size_t msg_store_since(uint64_t after_seq, char *out, size_t out_cap, uint64_t *last_seq);

/** @brief The newest seq given, 0 if none. */
uint64_t msg_store_last_seq(void);

#endif /* MESSAGE_STORE_H_ */
