#!/bin/sh
# #4099: with an export list, a qualified short call (`paint.red()`) named
# the module's private helper `red` before the export `paint_red` the short
# name stands for, and so ran a function the module keeps to itself. It now
# reaches the export; a bare call inside the module still reaches the helper.
set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
NAME=module_short_name_private
[ -x "$AE" ] || { echo "  [SKIP] $NAME: ae not built"; exit 0; }

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK" || true' EXIT
cp -R "$SCRIPT_DIR/paint" "$SCRIPT_DIR/main.ae" "$WORK/"
cd "$WORK"
export AETHER_HOME="$ROOT"

OUT="$("$AE" run main.ae 2>run.log)" || { sed 's/^/    /' run.log; echo "  [FAIL] $NAME: ae run main.ae"; exit 1; }
OUT="$(printf '%s' "$OUT" | tr -d '\r')"
[ "$OUT" = "42 42 1" ] || { echo "  [FAIL] $NAME: printed '$OUT', wanted '42 42 1'"; exit 1; }
echo "  [PASS] $NAME: a qualified short call reaches the export, not a private helper"
