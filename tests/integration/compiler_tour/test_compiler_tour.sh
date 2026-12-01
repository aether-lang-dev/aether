#!/bin/sh
# docs/compiler-tour.md follows one program through the compiler and names
# the function at each step. Its last table lists every function it names
# with its file; each must still be defined there (a line that starts the
# definition, not a prototype ending in `;`), or the tour sends a newcomer
# to code that is gone.
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
TOUR="$ROOT/docs/compiler-tour.md"
if [ ! -f "$TOUR" ]; then echo "  [FAIL] compiler_tour: docs/compiler-tour.md is missing"; exit 1; fi

rows="$(sed -n 's/^| `\([A-Za-z_][A-Za-z0-9_]*\)` | `\([^`]*\)` |$/\1 \2/p' "$TOUR")"
count=0
missing=""
for_each() {
    while read -r fn file; do
        [ -z "$fn" ] && continue
        count=$((count + 1))
        if [ ! -f "$ROOT/$file" ]; then
            missing="$missing $fn ($file: no such file)"
        elif ! grep -qE "^[A-Za-z_][A-Za-z0-9_ *]*[ *]${fn}\([^;]*\$" "$ROOT/$file"; then
            missing="$missing $fn ($file)"
        fi
    done
}
# A here-document keeps the loop in this shell, so its counts survive it.
for_each <<EOF
$rows
EOF

if [ "$count" -lt 20 ]; then
    echo "  [FAIL] compiler_tour: read $count functions from the table; expected the whole table"
    exit 1
fi
if [ -n "$missing" ]; then
    echo "  [FAIL] compiler_tour: not defined where the tour says:$missing"
    exit 1
fi
echo "  [PASS] compiler_tour ($count functions)"
