/* Copyright (c) 2026 Aether Developers. */
/* Verify — a checked reader for untrusted byte images: every read
 * bounds-checked, every declared length fitted into what remains, every
 * varint the shortest encoding, every link resolved against the marked
 * element starts, and one verdict (done()) for the whole walk. What is
 * checked is structure, not integrity: a checksum, not this module,
 * shows the file is the one that was written.
 *
 * The arithmetic is written to avoid overflow: lengths and offsets are
 * int64_t bounded by the image length, varints accumulate in uint64_t
 * with the 64-bit cap checked before the shift, and declared lengths
 * are compared as `unit > remaining / n` so the product n * unit is not
 * computed. Shifts are on unsigned values or bounded non-negative ones.
 * Keep it that way when changing this file. */

#include "aether_verify.h"

#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>

#include "../../runtime/aether_resource_caps.h"

struct Verify {
    const uint8_t* data; /* borrowed image bytes */
    int64_t len;         /* image length, >= 0 */
    int64_t pos;         /* read offset, in [0, len] */
    int failed;          /* sticky: the first failure is recorded */
    char err[256];       /* the first failure's message, NUL-terminated */
    uint8_t* marks;      /* link-target bitmap, one bit per image byte;
                          * NULL until the first mark() */
    size_t marks_bytes;  /* marks' allocation size, for the caps free */
    int64_t* links;      /* pending-link triples (target, at, null_ok) */
    int links_n;         /* pending links queued */
    int64_t links_cap;   /* links capacity, in triples */
};

/* Record the first failure and stop. Later calls are no-ops: the
 * message and the frozen offset both name what broke the image. */
static void vfail(Verify* v, const char* fmt, ...) {
    if (v->failed) return;
    v->failed = 1;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(v->err, sizeof(v->err), fmt, ap);
    va_end(ap);
}

/* `n` bytes are available at the offset (n >= 0 guaranteed by the
 * caller; pos <= len so rem >= 0 and n > rem cannot overflow). */
static int v_need(Verify* v, int64_t n, const char* what) {
    int64_t rem = v->len - v->pos;
    if (n > rem) {
        vfail(v, "read %s at offset %lld: only %lld bytes remain", what,
              (long long)v->pos, (long long)rem);
        return 0;
    }
    return 1;
}

Verify* aether_verify_open_raw(const void* data, int len) {
    if (len < 0) return NULL;
    if (!data && len > 0) return NULL;
    Verify* v = (Verify*)aether_caps_malloc(sizeof(*v));
    if (!v) return NULL;
    v->data = (const uint8_t*)data;
    v->len = (int64_t)len;
    v->pos = 0;
    v->failed = 0;
    v->err[0] = '\0';
    v->marks = NULL;
    v->marks_bytes = 0;
    v->links = NULL;
    v->links_n = 0;
    v->links_cap = 0;
    return v;
}

void aether_verify_free(Verify* v) {
    if (!v) return;
    if (v->marks) aether_caps_free(v->marks, v->marks_bytes);
    if (v->links) {
        aether_caps_free(v->links,
                         (size_t)(v->links_cap * 3 * (int64_t)sizeof(int64_t)));
    }
    aether_caps_free(v, sizeof(*v));
}

/* ---- reads ---------------------------------------------------------- */

int aether_verify_read_u8(Verify* v) {
    if (!v || v->failed) return 0;
    if (!v_need(v, 1, "u8")) return 0;
    return (int)v->data[v->pos++];
}

int aether_verify_read_be_u16(Verify* v) {
    if (!v || v->failed) return 0;
    if (!v_need(v, 2, "u16")) return 0;
    uint32_t x = ((uint32_t)v->data[v->pos] << 8) | (uint32_t)v->data[v->pos + 1];
    v->pos += 2;
    return (int)x;
}

int aether_verify_read_be_u32(Verify* v) {
    if (!v || v->failed) return 0;
    if (!v_need(v, 4, "u32")) return 0;
    uint32_t x = 0;
    for (int i = 0; i < 4; i++) x = (x << 8) | (uint32_t)v->data[v->pos + i];
    v->pos += 4;
    return (int)x;
}

long long aether_verify_read_be_u64(Verify* v) {
    if (!v || v->failed) return 0;
    if (!v_need(v, 8, "u64")) return 0;
    uint64_t x = 0;
    for (int i = 0; i < 8; i++) x = (x << 8) | (uint64_t)v->data[v->pos + i];
    v->pos += 8;
    return (long long)x;
}

int aether_verify_read_le_u16(Verify* v) {
    if (!v || v->failed) return 0;
    if (!v_need(v, 2, "u16")) return 0;
    uint32_t x = ((uint32_t)v->data[v->pos + 1] << 8) | (uint32_t)v->data[v->pos];
    v->pos += 2;
    return (int)x;
}

int aether_verify_read_le_u32(Verify* v) {
    if (!v || v->failed) return 0;
    if (!v_need(v, 4, "u32")) return 0;
    uint32_t x = 0;
    for (int i = 0; i < 4; i++) x |= (uint32_t)v->data[v->pos + i] << (8 * i);
    v->pos += 4;
    return (int)x;
}

long long aether_verify_read_le_u64(Verify* v) {
    if (!v || v->failed) return 0;
    if (!v_need(v, 8, "u64")) return 0;
    uint64_t x = 0;
    for (int i = 0; i < 8; i++) x |= (uint64_t)v->data[v->pos + i] << (8 * i);
    v->pos += 8;
    return (long long)x;
}

long long aether_verify_read_uleb(Verify* v) {
    if (!v || v->failed) return 0;
    int64_t start = v->pos;
    uint64_t acc = 0;
    int shift = 0;
    int k = 0;
    int terminated = 0;
    for (;;) {
        if (v->pos >= v->len) break;
        uint8_t b = v->data[v->pos];
        v->pos++;
        k++;
        uint64_t payload = (uint64_t)(b & 0x7f);
        /* At shift 63 only the low payload bit lands inside 64 bits;
         * anything wider is the "exceeds 64 bits" refusal, checked
         * before the shift so no shift ever asks for more than 63. */
        if (shift == 63 && (payload & 0x7e) != 0) {
            v->pos = start;
            vfail(v, "uleb128 at offset %lld: exceeds 64 bits", (long long)start);
            return 0;
        }
        acc |= payload << shift;
        if ((b & 0x80) == 0) {
            terminated = 1;
            break;
        }
        if (k >= 10) {
            v->pos = start;
            vfail(v, "uleb128 at offset %lld: more than 10 bytes",
                  (long long)start);
            return 0;
        }
        shift += 7;
    }
    if (!terminated) {
        v->pos = start;
        vfail(v, "uleb128 at offset %lld: unterminated", (long long)start);
        return 0;
    }
    /* Canonical: the shortest encoding for the value. A k-byte encoding
     * is minimal iff the value does not fit in k-1 bytes, i.e. iff it is
     * at least 2^(7*(k-1)). */
    if (k >= 2 && acc < (1ULL << (7 * (k - 1)))) {
        v->pos = start;
        vfail(v, "uleb128 at offset %lld: non-shortest encoding",
              (long long)start);
        return 0;
    }
    return (long long)acc;
}

long long aether_verify_read_sleb(Verify* v) {
    if (!v || v->failed) return 0;
    int64_t start = v->pos;
    uint64_t acc = 0;
    int shift = 0;
    int k = 0;
    uint8_t last = 0;
    int terminated = 0;
    for (;;) {
        if (v->pos >= v->len) break;
        uint8_t b = v->data[v->pos];
        v->pos++;
        k++;
        last = b;
        uint64_t payload = (uint64_t)(b & 0x7f);
        if (shift == 63) {
            /* The tenth byte holds bit 63 and its sign extension: 0x00
             * for a positive value, 0x7f for a negative one. Anything
             * else is wider than 64 bits, or a sign that is not
             * extended through the byte. */
            if (payload != 0x00 && payload != 0x7f) {
                v->pos = start;
                vfail(v, "sleb128 at offset %lld: exceeds 64 bits",
                      (long long)start);
                return 0;
            }
            acc |= (payload & 1) << 63;
        } else {
            acc |= payload << shift;
        }
        if ((b & 0x80) == 0) {
            terminated = 1;
            break;
        }
        if (k >= 10) {
            v->pos = start;
            vfail(v, "sleb128 at offset %lld: more than 10 bytes",
                  (long long)start);
            return 0;
        }
        shift += 7;
    }
    if (!terminated) {
        v->pos = start;
        vfail(v, "sleb128 at offset %lld: unterminated", (long long)start);
        return 0;
    }
    /* Sign-extend from the encoded width when it is under 64 bits; at
     * k == 10 the sign already sits in bit 63 (the tenth byte is 0x00
     * or 0x7f, checked above). */
    if (k * 7 < 64 && (last & 0x40)) acc |= (~0ULL) << (k * 7);
    int64_t val = (int64_t)acc;
    /* Canonical: the value must not fit in k-1 bytes. m-1 <= 62 keeps
     * the span shift inside int64. */
    if (k >= 2) {
        int m = 7 * (k - 1);
        int64_t span = (int64_t)1 << (m - 1);
        if (val >= -span && val <= span - 1) {
            v->pos = start;
            vfail(v, "sleb128 at offset %lld: non-shortest encoding",
                  (long long)start);
            return 0;
        }
    }
    return (long long)val;
}

const void* aether_verify_read_view(Verify* v, int64_t n) {
    if (!v || v->failed) return NULL;
    if (n < 0) {
        vfail(v, "read view at offset %lld: negative length %lld",
              (long long)v->pos, (long long)n);
        return NULL;
    }
    if (!v->data) {
        vfail(v, "read view at offset %lld: the image is empty",
              (long long)v->pos);
        return NULL;
    }
    if (!v_need(v, n, "view")) return NULL;
    const void* p = v->data + v->pos;
    v->pos += n;
    return p;
}

/* ---- checks --------------------------------------------------------- */

int aether_verify_expect_u8(Verify* v, int want) {
    if (!v || v->failed) return 0;
    if (want < 0 || want > 255) {
        vfail(v, "expected tag %d at offset %lld: tag is outside 0..255", want,
              (long long)v->pos);
        return 0;
    }
    if (!v_need(v, 1, "u8")) return 0;
    int b = (int)v->data[v->pos];
    if (b != want) {
        vfail(v, "expected tag %d at offset %lld: found %d", want,
              (long long)v->pos, b);
        return 0;
    }
    v->pos += 1;
    return 1;
}

int aether_verify_read_u8_range(Verify* v, int lo, int hi) {
    if (!v || v->failed) return 0;
    if (lo < 0 || hi > 255 || lo > hi) {
        vfail(v, "tag range %d..%d at offset %lld: outside 0..255 or inverted",
              lo, hi, (long long)v->pos);
        return 0;
    }
    if (!v_need(v, 1, "u8")) return 0;
    int b = (int)v->data[v->pos];
    if (b < lo || b > hi) {
        vfail(v, "tag %d at offset %lld: outside %d..%d", b, (long long)v->pos,
              lo, hi);
        return 0;
    }
    v->pos += 1;
    return b;
}

int aether_verify_reject(Verify* v, const char* msg) {
    if (!v || v->failed) return 0;
    vfail(v, "reject at offset %lld: %s", (long long)v->pos,
          msg ? msg : "(no reason given)");
    return 1;
}

int64_t aether_verify_declared(Verify* v, int64_t n, int64_t unit) {
    if (!v || v->failed) return 0;
    if (n < 0) {
        vfail(v, "declared length %lld at offset %lld: negative", (long long)n,
              (long long)v->pos);
        return 0;
    }
    if (unit < 0) {
        vfail(v, "declared element size %lld at offset %lld: negative",
              (long long)unit, (long long)v->pos);
        return 0;
    }
    int64_t rem = v->len - v->pos;
    /* n * unit <= rem without computing n * unit: for n > 0,
     * n <= rem / unit (floor) is exactly n * unit <= rem, and the
     * division cannot overflow. A hostile count from the wire is
     * refused here, before any allocation could ask for it. */
    if (n > 0 && unit > rem / n) {
        vfail(v, "declared length %lld x %lld at offset %lld: %lld bytes remain",
              (long long)n, (long long)unit, (long long)v->pos, (long long)rem);
        return 0;
    }
    return n;
}

int aether_verify_within(Verify* v, int64_t off, int64_t n) {
    if (!v || v->failed) return 0;
    if (off < 0 || n < 0) {
        vfail(v, "range %lld+%lld at offset %lld: negative bound", (long long)off,
              (long long)n, (long long)v->pos);
        return 0;
    }
    /* off + n <= len, checked as two bounded comparisons so the sum is
     * never computed (off and n are each up to the full int64 range). */
    if (n > v->len || off > v->len - n) {
        vfail(v, "range %lld+%lld at offset %lld: outside the %lld-byte image",
              (long long)off, (long long)n, (long long)v->pos, (long long)v->len);
        return 0;
    }
    return 1;
}

int aether_verify_skip(Verify* v, int64_t n) {
    if (!v || v->failed) return 0;
    if (n < 0) {
        vfail(v, "skip of %lld at offset %lld: negative", (long long)n,
              (long long)v->pos);
        return 0;
    }
    int64_t rem = v->len - v->pos;
    if (n > rem) {
        vfail(v, "skip at offset %lld: %lld bytes requested, %lld remain",
              (long long)v->pos, (long long)n, (long long)rem);
        return 0;
    }
    v->pos += n;
    return 1;
}

int aether_verify_seek(Verify* v, int64_t pos) {
    if (!v || v->failed) return 0;
    if (pos < 0 || pos > v->len) {
        vfail(v, "seek to %lld at offset %lld: outside the %lld-byte image",
              (long long)pos, (long long)v->pos, (long long)v->len);
        return 0;
    }
    v->pos = pos;
    return 1;
}

int aether_verify_expect_end(Verify* v) {
    if (!v || v->failed) return 0;
    if (v->pos != v->len) {
        vfail(v, "expect_end at offset %lld: %lld trailing bytes of a %lld-byte image",
              (long long)v->pos, (long long)(v->len - v->pos), (long long)v->len);
        return 0;
    }
    return 1;
}

int aether_verify_at_end(Verify* v) {
    if (!v) return 0;
    return v->pos == v->len ? 1 : 0;
}

/* ---- marks and links ------------------------------------------------ */

int aether_verify_mark(Verify* v, int64_t off) {
    if (!v || v->failed) return 0;
    if (off < 0 || off >= v->len) {
        vfail(v, "element start %lld at offset %lld: outside the %lld-byte image",
              (long long)off, (long long)v->pos, (long long)v->len);
        return 0;
    }
    if (!v->marks) {
        /* One bit per image byte, allocated on the first mark: an image
         * with no links pays nothing, and the bitmap is proportional to
         * the input rather than to any reservation. */
        v->marks_bytes = (size_t)((v->len + 7) / 8);
        v->marks = (uint8_t*)aether_caps_calloc(v->marks_bytes, 1);
        if (!v->marks) {
            v->marks_bytes = 0;
            vfail(v, "cannot allocate the link-target bitmap");
            return 0;
        }
    }
    v->marks[off >> 3] |= (uint8_t)(1u << (off & 7));
    return 1;
}

static int v_queue_link(Verify* v, int64_t off, int null_ok) {
    if (!v || v->failed) return 0;
    if (null_ok && off == 0) return 1; /* null: verified without a mark */
    if (v->links_n == (int)v->links_cap) {
        int64_t newcap = v->links_cap ? v->links_cap * 2 : 8;
        size_t oldb = (size_t)(v->links_cap * 3 * (int64_t)sizeof(int64_t));
        size_t newb = (size_t)(newcap * 3 * (int64_t)sizeof(int64_t));
        int64_t* nl = (int64_t*)aether_caps_realloc(v->links, oldb, newb);
        if (!nl) {
            vfail(v, "cannot grow the pending-link table");
            return 0;
        }
        v->links = nl;
        v->links_cap = newcap;
    }
    v->links[(size_t)v->links_n * 3 + 0] = off;
    v->links[(size_t)v->links_n * 3 + 1] = v->pos;
    v->links[(size_t)v->links_n * 3 + 2] = null_ok;
    v->links_n++;
    return 1;
}

int aether_verify_link(Verify* v, int64_t off) {
    return v_queue_link(v, off, 0);
}

int aether_verify_link_or_null(Verify* v, int64_t off) {
    return v_queue_link(v, off, 1);
}

int aether_verify_done(Verify* v) {
    if (!v) return 0;
    if (v->failed) return 0;
    for (int i = 0; i < v->links_n; i++) {
        int64_t off = v->links[(size_t)i * 3 + 0];
        int64_t at = v->links[(size_t)i * 3 + 1];
        int null_ok = (int)v->links[(size_t)i * 3 + 2];
        if (null_ok && off == 0) continue;
        /* The short-circuit order keeps a hostile offset (negative or
         * past the image) from indexing the bitmap. */
        int marked = off >= 0 && off < v->len && v->marks &&
                     (v->marks[off >> 3] & (1u << (off & 7)));
        if (!marked) {
            vfail(v, "link at offset %lld: %lld is not a marked element start",
                  (long long)at, (long long)off);
            return 0;
        }
    }
    return 1;
}

/* ---- verdict and accessors ------------------------------------------ */

int aether_verify_failed(Verify* v) {
    /* A NULL verifier has failed: there is nothing to verify. */
    return v ? v->failed : 1;
}

const char* aether_verify_error(Verify* v) {
    if (!v) return "";
    return v->err;
}

int64_t aether_verify_pos(Verify* v) {
    return v ? v->pos : 0;
}

int64_t aether_verify_remaining(Verify* v) {
    return v ? v->len - v->pos : 0;
}