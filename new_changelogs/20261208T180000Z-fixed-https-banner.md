- **A TLS server's banner says https.** The console monitor's "Server
  running at" line said `http://` for every server, so an HTTPS server
  told its reader to open a URL it would not answer. The banner now reads
  the scheme from the server it reports on when the server starts
  listening (`http.server_set_tls` before or after `console_monitor`),
  through `http_server_monitor_tls()`, which answers inside a monitor
  event. The HTTP examples and the Build a Service guide no longer print
  a "listening" line of their own beside the banner.
