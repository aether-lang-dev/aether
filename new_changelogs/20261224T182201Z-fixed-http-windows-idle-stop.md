- **On Windows, stopping a plain HTTP server wakes idle readers.** A client
  that connected without sending a request could hold up `http.server_stop`
  until the idle timeout. Workers waiting for the first byte now receive
  a stop signal. Requests already in progress keep their original deadlines.
