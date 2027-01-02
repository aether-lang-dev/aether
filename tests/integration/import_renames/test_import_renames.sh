#!/bin/sh
# Names a selective import brings in.
#
# `import m (Job as Work)` renamed functions and constants only: `Work { n: 1 }`
# named no struct, and an enum the same (slint-ports). And a local assigned
# the name of an imported constant, `SIZE = 7`, was ignored: the program went
# on reading the module's value, without a word. `hits += 1` on a module's own
# variable was an undefined name, in the module and through an import.
set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
[ -x "$AE" ] || [ -x "$AE.exe" ] || { echo "  [SKIP] import_renames: ae not built"; exit 0; }

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK" || true' EXIT
cp -R "$SCRIPT_DIR/al" "$SCRIPT_DIR/"*.ae "$WORK/"
cd "$WORK"

failed=0
expect() {
    got="$(AETHER_HOME="$ROOT" "$AE" run "$1.ae" 2>"$1.log" | tr -d '\r')" || true
    if [ "$got" != "$2" ]; then
        echo "  [FAIL] import_renames: $1.ae printed:"
        echo "$got" | sed 's/^/    /'
        echo "    and not:"
        echo "$2" | sed 's/^/    /'
        head -10 "$1.log" | sed 's/^/    /'
        failed=1
    fi
}

expect types "4 10 mine true 7"
expect locals "7 1 21 301
41 41
47 47 8 1"
expect star "7 3"

[ "$failed" = 0 ] || exit 1
echo "  [PASS] import_renames: structs and enums under another name, and locals named as an imported constant"
