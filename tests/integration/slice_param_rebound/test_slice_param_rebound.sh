#!/bin/sh
# A slice parameter the function binds again (`v = make([]int, 1)`) takes a
# reference of its own where the body starts, as a local does, so the
# stores that bind it again give back what it held and its exits give back
# the last. Borrowed as it came, nothing held the buffer a binding gave it,
# and it leaked (seen with a view of the parameter taken first). The
# caller's buffer is untouched.
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
export AETHER_CACHE_DIR="$TMP/cache"

if ! "$AE" build "$SCRIPT_DIR/prog.ae" -o "$TMP/prog" > "$TMP/build.log" 2>&1; then
    echo "  [FAIL] slice_param_rebound: build failed"
    sed 's/^/        /' "$TMP/build.log" | head -8
    exit 1
fi
out="$("$TMP/prog" 2>&1)"
if [ "$out" != "3 7 9 6 7 1" ]; then
    echo "  [FAIL] slice_param_rebound: printed '$out'"
    exit 1
fi
if [ "$(uname -s)" = Darwin ] && command -v leaks >/dev/null 2>&1; then
    if ! leaks --atExit -- "$TMP/prog" > "$TMP/leaks.out" 2>&1; then
        if grep -qE "[1-9][0-9]* leaks? for" "$TMP/leaks.out"; then
            echo "  [FAIL] slice_param_rebound: a buffer leaked"
            grep -E "leaks? for|ROOT LEAK" "$TMP/leaks.out" | sed 's/^/        /' | head -4
            exit 1
        fi
    fi
fi
echo "  [PASS] slice_param_rebound: a parameter bound again gives back what it held"
