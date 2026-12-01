/* aether_h2_gate.h: whether this build serves HTTP/2 (#3750).
 *
 * HTTP/2 is built only against a libnghttp2 that has every flood limit the
 * server sets on a session (aether_h2.c): the SETTINGS and PING ack limits
 * (nghttp2 1.40.0), the rapid reset rate limit (1.60.0, CVE-2023-44487) and
 * the CONTINUATION limit (1.61.0, CVE-2024-28182). Built against an older
 * one, the session went without the options that library lacks, and the
 * build said nothing of it.
 *
 * The version is read from the header the C compiles against
 * (NGHTTP2_VERSION_NUM), not from pkg-config, so a build that names its
 * nghttp2 another way (a cross sysroot, the fuzz harness) is held to the
 * same floor. Older, AETHER_HAS_NGHTTP2 is taken back and HTTP/2 reports
 * itself unavailable, as it does without libnghttp2, naming the version
 * found and the one needed (AETHER_H2_UNAVAILABLE); HTTP/1.1 is unchanged.
 * The build does not fail: libnghttp2 is an optional dependency the build
 * detects, and its absence never fails it.
 *
 * Include this before the first test of AETHER_HAS_NGHTTP2. */
#ifndef AETHER_H2_GATE_H
#define AETHER_H2_GATE_H

#define AETHER_NGHTTP2_MIN_VERSION     "1.61.0"
#define AETHER_NGHTTP2_MIN_VERSION_NUM 0x013d00

#if defined(AETHER_HAS_NGHTTP2)
#include <nghttp2/nghttp2ver.h>
#if !defined(NGHTTP2_VERSION_NUM) || NGHTTP2_VERSION_NUM < AETHER_NGHTTP2_MIN_VERSION_NUM
#undef AETHER_HAS_NGHTTP2
#if defined(NGHTTP2_VERSION)
#define AETHER_NGHTTP2_TOO_OLD NGHTTP2_VERSION
#else
#define AETHER_NGHTTP2_TOO_OLD "of an unknown version"
#endif
#endif
#endif

/* What an HTTP/2 call returns where the build has no HTTP/2. */
#if defined(AETHER_NGHTTP2_TOO_OLD)
#define AETHER_H2_UNAVAILABLE                                                          \
    "HTTP/2 unavailable: built against libnghttp2 " AETHER_NGHTTP2_TOO_OLD              \
    ", and HTTP/2 needs " AETHER_NGHTTP2_MIN_VERSION " or newer, the first with every " \
    "flood limit the server sets; install it and rebuild"
#else
#define AETHER_H2_UNAVAILABLE "HTTP/2 unavailable: built without libnghttp2"
#endif

#endif /* AETHER_H2_GATE_H */
