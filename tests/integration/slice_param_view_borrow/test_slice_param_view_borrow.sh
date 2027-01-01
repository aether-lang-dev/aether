#!/bin/sh
# A local only ever given views of a parameter the function borrows
# borrows as the parameter does: the caller holds the buffer for the whole
# call (R3), so `r = v[i..i + 2]` in a loop takes no reference, journals
# nothing and gives nothing back on each turn (R5). Measured on a loop of
# three-element records it cost 18% over indexing v in place. A move out
# of such a local (a return, a field, a tuple, a closure that names it)
# still copies, so what it moved to outlives `free` of the source.
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
AETHERC="$ROOT/build/aetherc"

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
export AETHER_CACHE_DIR="$TMP/cache"

if ! "$AETHERC" "$SCRIPT_DIR/prog.ae" "$TMP/prog.c" > "$TMP/c.log" 2>&1; then
    echo "  [FAIL] slice_param_view_borrow: aetherc failed"
    sed 's/^/        /' "$TMP/c.log" | head -8
    exit 1
fi
# The loop's view: no copy, no journal, no release.
body="$(awk '/^int loop_sum\(AetherSlice v\) \{/,/^}/' "$TMP/prog.c")"
[ -n "$body" ] || { echo "  [FAIL] slice_param_view_borrow: loop_sum not found in the C"; exit 1; }
if printf '%s\n' "$body" | grep -qE 'aether_slice_copy|aether_slice_journal|aether_slice_release'; then
    echo "  [FAIL] slice_param_view_borrow: a view of a borrowed parameter still takes a reference"
    printf '%s\n' "$body" | grep -E 'aether_slice_copy|aether_slice_journal|aether_slice_release' | sed 's/^/        /'
    exit 1
fi
# A returned view is copied.
awk '/^AetherSlice first\(AetherSlice v\) \{/,/^}/' "$TMP/prog.c" | grep -q 'aether_slice_copy' || {
    echo "  [FAIL] slice_param_view_borrow: a returned view of a parameter is not copied"; exit 1; }

if ! "$AE" build "$SCRIPT_DIR/prog.ae" -o "$TMP/prog" > "$TMP/build.log" 2>&1; then
    echo "  [FAIL] slice_param_view_borrow: build failed"
    sed 's/^/        /' "$TMP/build.log" | head -8
    exit 1
fi
out="$("$TMP/prog" 2>&1)"
if [ "$out" != "$(printf '2 2 2 3 4 21 2\n3 1 3')" ]; then
    echo "  [FAIL] slice_param_view_borrow: printed '$out'"
    exit 1
fi
if [ "$(uname -s)" = Darwin ] && command -v leaks >/dev/null 2>&1; then
    if ! leaks --atExit -- "$TMP/prog" > "$TMP/leaks.out" 2>&1; then
        if grep -qE "[1-9][0-9]* leaks? for" "$TMP/leaks.out"; then
            echo "  [FAIL] slice_param_view_borrow: a value leaked"
            grep -E "leaks? for" "$TMP/leaks.out" | sed 's/^/        /' | head -3
            exit 1
        fi
    fi
fi
echo "  [PASS] slice_param_view_borrow: a view of a borrowed parameter borrows"
