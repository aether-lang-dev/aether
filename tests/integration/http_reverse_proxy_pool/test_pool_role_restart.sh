#!/usr/bin/env bash
# Model the parent running first after fork. The child has not yet opened
# its output, so replace just that background command with an empty job.
set -eu
dir=$(cd "$(dirname "$0")" && pwd)
TMPDIR=$(mktemp -d) || exit 1
trap 'rm -rf "$TMPDIR"' EXIT
awk '
    /"\$TMPDIR\/server" "\$role"/ { print "    : &"; mocked++; next }
    { print }
    END { if (mocked != 1) exit 1 }
' "$dir/pool_roles.sh" > "$TMPDIR/roles.sh"
. "$TMPDIR/roles.sh"

printf 'READY 45373\n' > "$TMPDIR/proxy_cache.log"
start_proc proxy_cache
wait "$PID_proxy_cache"
if [ -s "$TMPDIR/proxy_cache.log" ]; then
    echo '  [FAIL] previous proxy port still visible before the child runs'
    exit 1
fi
echo '  [PASS] proxy restart clears the old readiness line before fork'
