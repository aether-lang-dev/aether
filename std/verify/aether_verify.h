/* Copyright (c) 2026 Aether Developers. */
#ifndef AETHER_VERIFY_H
#define AETHER_VERIFY_H

#include <stdint.h>

/* std.verify — a checked reader for byte images the program does not
 * trust.
 *
 * A reader of a wire format or a foreign file walks the whole image
 * through these calls first and builds a value only when done() is
 * true. That order is the caller's to keep. A bad image records its
 * first failure and freezes there. What is checked is structure (no
 * read past the end, no declared length the image cannot hold, no link
 * that is not a marked element start, no tag out of range, no
 * non-shortest varint), not integrity: edited payload bytes are still
 * well formed, so use a checksum if you need tamper detection.
 *
 * BORROW SEMANTICS: the verifier borrows the image (aether_verify_open_
 * raw) and must not outlive it. aether_verify_free reclaims the
 * verifier, its link-target bitmap and its pending-link table; never
 * the image.
 *
 * FREEZE SEMANTICS: the first failure is recorded with the offset that
 * broke the image, and from then on every operation is a no-op that
 * returns the failure value — pos() stays pointing at the byte that
 * broke it. Queries (failed, done, error, pos, remaining, at_end) keep
 * working; the verdict is done(). */

typedef struct Verify Verify;

/* Open a verifier over `len` bytes at `data`. NULL when len is
 * negative, when data is NULL with a positive len, or on allocation
 * failure. An empty image (NULL, 0) is valid: every read of it fails
 * with "only 0 bytes remain". Borrows `data`. */
Verify* aether_verify_open_raw(const void* data, int len);

/* Free the verifier, its lazily-allocated link-target bitmap and its
 * pending-link table. Does NOT free the borrowed image. Idempotent on
 * NULL. */
void aether_verify_free(Verify* v);

/* ---- reads ----------------------------------------------------------
 * Every read returns the value read (a u32/u64 as its bit pattern, a
 * uleb128/sleb128 likewise) or 0 / NULL on failure, recording the
 * failure and freezing the offset. A failed read looks like a zero:
 * ask failed() or done(), do not judge by the value. */

int aether_verify_read_u8(Verify* v);
int aether_verify_read_be_u16(Verify* v);
int aether_verify_read_be_u32(Verify* v);
long long aether_verify_read_be_u64(Verify* v);
int aether_verify_read_le_u16(Verify* v);
int aether_verify_read_le_u32(Verify* v);
long long aether_verify_read_le_u64(Verify* v);

/* ULEB128 / SLEB128, canonical encodings only: the shortest encoding
 * for the value, at most 10 bytes, at most 64 bits. Records "untermi-
 * nated", "more than 10 bytes", "exceeds 64 bits" or "non-shortest
 * encoding" otherwise. */
long long aether_verify_read_uleb(Verify* v);
long long aether_verify_read_sleb(Verify* v);

/* The next `n` bytes as a borrowed view, advancing past them without
 * copying. NULL (failure recorded) when n is negative or fewer than n
 * bytes remain. An empty image (NULL data) fails every view, a
 * zero-length one included. The view is valid until the image is. */
const void* aether_verify_read_view(Verify* v, int64_t n);

/* ---- checks ---------------------------------------------------------
 * Each returns 1 on success and 0 with the failure recorded otherwise
 * (declared returns n or 0). A failed operation leaves the offset
 * frozen where it was. */

/* Read one byte and require it to equal `want` (0..255): the framing
 * and tag check. A `want` outside 0..255 is itself a recorded failure. */
int aether_verify_expect_u8(Verify* v, int want);

/* Read one byte and require lo <= b <= hi (with 0 <= lo <= hi <= 255):
 * "every tag is in range". Returns the byte, or 0 recorded. */
int aether_verify_read_u8_range(Verify* v, int lo, int hi);

/* Record a failure of a format rule no primitive names (a semantic
 * refusal — an invalid UTF-8 payload, a bad magic the caller compared
 * by hand). The message is recorded at the current offset; the first
 * failure wins, later rejects are no-ops. Returns 1 when this reject
 * was the recorded one. */
int aether_verify_reject(Verify* v, const char* msg);

/* The declared length is acceptable: n * unit bytes (an element count
 * times its element size, or a byte count for unit 1) must fit in what
 * remains, checked as `unit > remaining / n` so the product is never
 * computed and a hostile count can neither overflow the arithmetic nor
 * ask for the allocation. Returns n on success, 0 recorded otherwise.
 * Gate wire counts with this before using them as a loop bound, and
 * bail on failed() when it records. */
int64_t aether_verify_declared(Verify* v, int64_t n, int64_t unit);

/* The range [off, off+n) lies within the image, checked overflow-safe
 * (off and n each against len, the sum never computed). A pure check:
 * the offset does not move. For the absolute offsets a format's own
 * fields name. */
int aether_verify_within(Verify* v, int64_t off, int64_t n);

/* Advance by `n` bytes, overflow-safe: recorded failure when n is
 * negative or more than remain. */
int aether_verify_skip(Verify* v, int64_t n);

/* Move the offset to `pos`, which must be within [0, len]; recorded
 * failure (offset frozen) otherwise. */
int aether_verify_seek(Verify* v, int64_t pos);

/* Require the walk to end exactly at the image's end: framing
 * completeness, catching truncation and trailing garbage alike. */
int aether_verify_expect_end(Verify* v);

/* 1 when the offset is at the image's end (pure query; expect_end
 * records when it is not). */
int aether_verify_at_end(Verify* v);

/* ---- marks and links -------------------------------------------------
 * The link discipline for images whose fields name offsets into the
 * image itself (an element pool, a tree's child pointers). The walk
 * marks every legal target — an element start — as it goes; a link
 * field is queued and resolved when done() runs, so a link may point
 * forward to an element the walk has not reached yet. The mark bitmap
 * is one bit per image byte, allocated on the first mark: an image
 * with no links pays nothing. */

/* Register `off` as a legal link target (an element start). Recorded
 * failure when off is outside [0, len). */
int aether_verify_mark(Verify* v, int64_t off);

/* Queue a pending link: `off` must be a marked element start, checked
 * at done(). 0 is an offset like any other here: it passes only when
 * offset 0 is marked — use link_or_null where 0 means null. The offset
 * the link was queued at is what error() names. */
int aether_verify_link(Verify* v, int64_t off);

/* link() where the field is optional: 0 is null and passes without a
 * mark; any other value must be a marked element start at done(). */
int aether_verify_link_or_null(Verify* v, int64_t off);

/* ---- verdict and accessors ------------------------------------------ */

/* 1 when any read or check has failed so far. The cheap early bail:
 * check before using a wire count as a loop bound. 1 for a NULL
 * verifier — there is nothing to verify. */
int aether_verify_failed(Verify* v);

/* The verdict: resolve every pending link against the marks and
 * return 1 when the image is fully verified, 0 otherwise. Idempotent,
 * and marks or links added after a successful done() are seen by the
 * next call; a 0 freezes the verifier like any other failure — for a
 * corrected image, open a fresh one. */
int aether_verify_done(Verify* v);

/* The first failure recorded, naming the offset that broke the image,
 * or "" when nothing has failed. A pointer into the verifier: valid
 * until aether_verify_free. */
const char* aether_verify_error(Verify* v);

int64_t aether_verify_pos(Verify* v);
int64_t aether_verify_remaining(Verify* v);

#endif /* AETHER_VERIFY_H */