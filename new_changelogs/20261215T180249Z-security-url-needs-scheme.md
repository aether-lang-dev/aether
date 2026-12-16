- **A URL with no scheme is refused, not fetched over plain HTTP.**
  `http.get("example.com/x")`, a `std.http.client` request to
  `"localhost:8080/x"` and a redirect resolved against a scheme-less base all
  used to go out as cleartext HTTP on port 80, so a caller who forgot
  `https://` silently lost TLS. Each now fails with "URL has no scheme: write
  https:// (or http://) before the host". Flagged by CodeQL's
  `cpp/non-https-url` on the aether-emitted-c mirror.
