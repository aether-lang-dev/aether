#!/bin/sh
# Two modules each bind the name __x with @extern("sym"), to different C
# functions. Each module's own calls of __x reach its own binding: the
# merge renames them to <ns>___x, as it renames calls of its functions.
# Before, both modules' calls took the binding the program met first, so
# pa.two called abs and printed 197.
set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
[ -x "$AE" ] || { echo "  [SKIP] module_extern_same_name: ae not built"; exit 0; }

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK" || true' EXIT
cp -R "$SCRIPT_DIR/src" "$SCRIPT_DIR/app.ae" "$WORK/"
cd "$WORK"

OUT="$(AETHER_HOME="$ROOT" "$AE" run app.ae 2>&1)" || { echo "$OUT"; echo "  [FAIL] module_extern_same_name: ae run"; exit 1; }
if [ "$(echo "$OUT" | tail -1)" != "97 165" ]; then
    echo "$OUT"
    echo "  [FAIL] module_extern_same_name: expected \"97 165\" (abs, then toupper + 100)"
    exit 1
fi
echo "  [PASS] module_extern_same_name: each module's @extern binding is its own"
