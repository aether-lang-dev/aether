- **A request body that stalls past the idle timeout is answered 408 over
  OpenSSL on Windows too.** The read under the body's deadline recorded
  the timeout (WSAETIMEDOUT) and then turned the socket back to blocking,
  and a successful `ioctlsocket` sets Windows' last socket error to 0, so
  the body read saw no timeout and the connection closed with no answer;
  plain HTTP and the pure-Aether TLS server answered 408. The error is now
  kept across the mode change. The slow-clients harness checks a 1 s stall
  through all three backends on every run (#3957).
