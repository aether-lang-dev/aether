/* aether_h2_gate.h: whether a server may serve HTTP/2 (#3750).
 *
 * The server sets nghttp2's flood limits on every session (aether_h2.c):
 * the SETTINGS and PING ack limits (nghttp2 1.40.0), the rapid reset rate
 * limit (1.60.0, CVE-2023-44487) and the CONTINUATION limit (1.61.0,
 * CVE-2024-28182). Each exists from the release named, so against an older
 * libnghttp2 the session goes without the ones it lacks.
 *
 * So HTTP/2 is off by default below 1.61.0: http.server_set_h2 refuses,
 * naming the version found, the one needed and the way to opt in
 * (AETHER_H2_OLDER_REFUSED). Distributions backport the CVE fixes into
 * older versions (Ubuntu 24.04's 1.59.0, 22.04's 1.43.0), where the
 * library defends itself without the options, so a server may opt in with
 * http.server_allow_h2_older_nghttp2(server): it then serves HTTP/2 with
 * every limit the library has. The version is read from the header the C
 * compiles against (NGHTTP2_VERSION_NUM), not from pkg-config, so a build
 * that names its nghttp2 another way (a cross sysroot, the fuzz harness)
 * is held to the same floor. Without libnghttp2, HTTP/2 stays unavailable
 * and the opt-in says so (AETHER_H2_UNAVAILABLE).
 *
 * Include this before the first test of AETHER_HAS_NGHTTP2. */
#ifndef AETHER_H2_GATE_H
#define AETHER_H2_GATE_H

#define AETHER_NGHTTP2_MIN_VERSION     "1.61.0"
#define AETHER_NGHTTP2_MIN_VERSION_NUM 0x013d00

#if defined(AETHER_HAS_NGHTTP2)
#include <nghttp2/nghttp2ver.h>
#if !defined(NGHTTP2_VERSION_NUM) || NGHTTP2_VERSION_NUM < AETHER_NGHTTP2_MIN_VERSION_NUM
#if defined(NGHTTP2_VERSION)
#define AETHER_NGHTTP2_OLDER NGHTTP2_VERSION
#else
#define AETHER_NGHTTP2_OLDER "of an unknown version"
#endif
#endif
#endif

/* What an HTTP/2 call returns where the build has no libnghttp2. */
#define AETHER_H2_UNAVAILABLE "HTTP/2 unavailable: built without libnghttp2"

#if defined(AETHER_NGHTTP2_OLDER)
/* What http.server_set_h2 returns against an older libnghttp2 until the
 * server opts in. */
#define AETHER_H2_OLDER_REFUSED                                                        \
    "HTTP/2 off: built against libnghttp2 " AETHER_NGHTTP2_OLDER ", older than "      \
    AETHER_NGHTTP2_MIN_VERSION ", the first with every flood limit the server sets "  \
    "(rapid reset, CVE-2023-44487, from 1.60.0; CONTINUATION, CVE-2024-28182, from "  \
    "1.61.0). If your libnghttp2 carries those fixes backported, call "               \
    "http.server_allow_h2_older_nghttp2(server) before http.server_set_h2; else "    \
    "install " AETHER_NGHTTP2_MIN_VERSION " or newer and rebuild"
#endif

/* http.server_set_h2's answer, given whether the server opted in to an
 * older libnghttp2: "" when HTTP/2 may be served. */
static inline const char* aether_h2_gate_set(int allow_older) {
#if !defined(AETHER_HAS_NGHTTP2)
    (void)allow_older;
    return AETHER_H2_UNAVAILABLE;
#elif defined(AETHER_NGHTTP2_OLDER)
    return allow_older ? "" : AETHER_H2_OLDER_REFUSED;
#else
    (void)allow_older;
    return "";
#endif
}

/* http.server_allow_h2_older_nghttp2's answer: "" where there is a
 * libnghttp2 to opt in to (of any version: from 1.61.0 the call changes
 * nothing), AETHER_H2_UNAVAILABLE where there is none. */
static inline const char* aether_h2_gate_allow_older(void) {
#if defined(AETHER_HAS_NGHTTP2)
    return "";
#else
    return AETHER_H2_UNAVAILABLE;
#endif
}

#endif /* AETHER_H2_GATE_H */
