- **HTTP/2 against a libnghttp2 older than 1.61.0 is off by default, and a
  server opts in with `http.server_allow_h2_older_nghttp2(server)`.** The
  server sets nghttp2's flood limits on every session (the SETTINGS and
  PING ack limits, the rapid reset limit for CVE-2023-44487 and the
  CONTINUATION limit for CVE-2024-28182), but each exists only from the
  libnghttp2 release that brought it, so against an older library a session
  went without the ones it lacks and nothing beyond a build warning said
  so. `http.server_set_h2` now refuses there, naming the version found, the
  one needed (1.61.0) and the call. Distributions backport those fixes into
  older versions (Ubuntu 24.04's 1.59.0, 22.04's 1.43.0): for such a
  library a server calls `http.server_allow_h2_older_nghttp2` first, and
  then serves HTTP/2 with every limit its libnghttp2 has. Without
  libnghttp2, HTTP/2 stays unavailable and the call says so (#3750).
