#!/bin/sh
# A module reads another's const table: a string field is compared by content.
# Run from its own directory, where lib/ is: one module of it imports another.
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
if [ ! -x "$AE" ] && [ -x "$AE.exe" ]; then AE="$AE.exe"; fi
if [ ! -x "$AE" ]; then echo "  [SKIP] module_const_array_string_field: $AE not built"; exit 0; fi
TMPDIR="$(mktemp -d)" || exit 1
trap 'rm -rf "$TMPDIR"' EXIT

cd "$SCRIPT_DIR" || exit 1
if ! "$AE" run main.ae >"$TMPDIR/out" 2>&1 || ! grep -q '^PASS: ' "$TMPDIR/out"; then
    echo "  [FAIL] module_const_array_string_field"
    sed 's/^/    /' "$TMPDIR/out" | head -20
    exit 1
fi
echo "  [PASS] module_const_array_string_field: $(sed -n 's/^PASS: //p' "$TMPDIR/out" | tr -d '\r')"
exit 0
