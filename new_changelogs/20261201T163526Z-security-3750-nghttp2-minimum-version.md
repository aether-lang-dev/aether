- **HTTP/2 is built only against libnghttp2 1.61.0 or newer.** The server
  sets nghttp2's flood limits on every session (the SETTINGS and PING ack
  limits, the rapid reset limit for CVE-2023-44487 and the CONTINUATION
  limit for CVE-2024-28182), but each was compiled in only when the
  libnghttp2 header was new enough to have it, so a build against an older
  one served HTTP/2 without them and said nothing beyond a build warning.
  Against a libnghttp2 older than 1.61.0, HTTP/2 now reports itself
  unavailable, as it does without libnghttp2: `http.server_set_h2` returns
  a message naming the version found and the one needed, and HTTP/1.1 is
  unchanged. Install libnghttp2 1.61.0 or newer to serve HTTP/2 (#3750).
