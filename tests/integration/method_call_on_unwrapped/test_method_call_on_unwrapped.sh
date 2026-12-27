#!/bin/sh
# `r!.box()` is the function that takes what r holds, not this file's own box.
# Run from its own directory, where lib/ is: one module of it imports another.
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
if [ ! -x "$AE" ] && [ -x "$AE.exe" ]; then AE="$AE.exe"; fi
if [ ! -x "$AE" ]; then echo "  [SKIP] method_call_on_unwrapped: $AE not built"; exit 0; fi
TMPDIR="$(mktemp -d)" || exit 1
trap 'rm -rf "$TMPDIR"' EXIT

cd "$SCRIPT_DIR" || exit 1
if ! "$AE" run main.ae >"$TMPDIR/out" 2>&1 || ! grep -q '^PASS: ' "$TMPDIR/out"; then
    echo "  [FAIL] method_call_on_unwrapped"
    sed 's/^/    /' "$TMPDIR/out" | head -20
    exit 1
fi
echo "  [PASS] method_call_on_unwrapped: $(sed -n 's/^PASS: //p' "$TMPDIR/out" | tr -d '\r')"
exit 0
