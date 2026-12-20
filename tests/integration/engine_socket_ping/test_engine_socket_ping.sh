#!/bin/sh
# An optional check against a real container engine: GET /_ping over the
# Docker or Podman Engine API's Unix socket must answer 200 "OK", buffered
# and streamed (main.ae). The engine is found, never started: candidates are
# tried in priority order — DOCKER_HOST when it names a unix:// socket, then
# a Podman machine's API socket, the rootless and rootful Podman sockets,
# then /var/run/docker.sock. A socket FILE with nothing listening behind it
# is stale, not a failed engine — a stopped podman machine leaves its socket
# file behind — so the next candidate is tried. The test FAILs only when an
# engine answers something other than 200 "OK" (or the transport says
# something other than "nothing is listening"), and SKIPs when no candidate
# is reachable.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
NAME=engine_socket_ping

[ -x "$AE" ] || { echo "  [SKIP] $NAME: $AE not built"; exit 0; }

# The candidates, one per line, in priority order. A newline-delimited
# string so a socket path containing a space survives to the probe loop.
cands=""
add_cand() {
    if [ -z "$cands" ]; then
        cands="$1"
    else
        cands="$cands
$1"
    fi
}

case "${DOCKER_HOST:-}" in
    unix://*) add_cand "${DOCKER_HOST#unix://}" ;;
esac
if [ -z "$cands" ] && command -v podman >/dev/null 2>&1 && [ "$(uname -s)" = Darwin ]; then
    p=$(podman machine inspect --format '{{.ConnectionInfo.PodmanSocket.Path}}' 2>/dev/null | head -1)
    [ -n "$p" ] && add_cand "$p"
fi
for p in "${XDG_RUNTIME_DIR:-/nonexistent}/podman/podman.sock" /run/podman/podman.sock /var/run/docker.sock; do
    add_cand "$p"
done

# Try each candidate socket and classify main.ae's verdict:
#   ^PASS                        -> the engine answered: PASS, on this socket
#   FAIL ... connection refused /
#       nothing is listening     -> nothing behind the socket file: stale,
#                                   try the next candidate
#   any other FAIL               -> an engine answered wrongly (or the
#                                   transport said something else): a real
#                                   failure, judged here
result=0
stale=""
while IFS= read -r sock; do
    [ -n "$sock" ] || continue
    [ -S "$sock" ] || continue
    # A socket this user cannot open is not ours to judge (a root-owned
    # docker.sock without the docker group): skipped, as before.
    [ -w "$sock" ] || continue
    out=$( cd "$SCRIPT_DIR" && AE_ENGINE_SOCKET="$sock" "$AE" run main.ae 2>&1 )
    rc=$?
    if [ "$rc" -eq 0 ] && printf '%s\n' "$out" | grep -q '^PASS'; then
        result=1
        pass_line=$(printf '%s\n' "$out" | grep '^PASS' | sed 's/^PASS: //')
        pass_sock=$sock
        break
    fi
    if printf '%s\n' "$out" | grep -q -e 'connection refused' -e 'nothing is listening'; then
        stale="$stale $sock"
        continue
    fi
    result=2
    fail_sock=$sock
    fail_rc=$rc
    fail_out=$out
    break
done <<EOF
$cands
EOF

if [ "$result" -eq 1 ]; then
    echo "  [PASS] $NAME: $pass_line ($pass_sock)"
    exit 0
fi
if [ "$result" -eq 2 ]; then
    echo "  [FAIL] $NAME: over $fail_sock (exit $fail_rc)"
    printf '%s\n' "$fail_out" | head -20 | sed 's/^/          /'
    exit 1
fi
echo "  [SKIP] $NAME: no Docker or Podman API socket reachable${stale:+ (stale socket file(s):$stale)}"
exit 0
