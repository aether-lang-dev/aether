- **The optional container-engine ping no longer fails on a machine whose
  podman machine is stopped.** `tests/integration/engine_socket_ping` took
  a socket FILE's existence for "an engine is here": a stopped podman
  machine leaves its socket file behind, the test committed to it, got
  connection-refused, and reported FAIL — even with another engine answering
  happily at `/var/run/docker.sock` (OrbStack, Docker Desktop). Candidates
  are now tried in priority order (DOCKER_HOST, the podman machine's socket,
  the rootless/rootful podman sockets, `/var/run/docker.sock`); a socket
  file with nothing listening behind it is stale and is skipped, and the
  test FAILs only when an engine answers something other than 200 "OK" —
  it still SKIPs when no candidate is reachable, naming the stale files.