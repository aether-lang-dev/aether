#!/bin/sh
# The program `ae init` writes is the first Aether a newcomer reads, so it is
# written as the rest of the project is: in the formatter's layout, with
# println and no semicolon. It used to be `print("Hello from NAME!\n");`,
# which `ae fmt --check` rejected. The project it makes also runs and says
# hello by its name.
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
if [ ! -x "$AE" ] && [ -x "$AE.exe" ]; then AE="$AE.exe"; fi
if [ ! -x "$AE" ]; then echo "  [SKIP] ae_init_starter: $AE not built"; exit 0; fi
TMPDIR="$(mktemp -d)"; trap 'rm -rf "$TMPDIR"' EXIT

cd "$TMPDIR" || exit 1
if ! "$AE" init starter >"$TMPDIR/init.log" 2>&1; then
    echo "  [FAIL] ae_init_starter: ae init failed"; sed 's/^/    /' "$TMPDIR/init.log" | head -8; exit 1
fi
MAIN="$TMPDIR/starter/src/main.ae"
if [ ! -f "$MAIN" ]; then echo "  [FAIL] ae_init_starter: no src/main.ae"; exit 1; fi
if grep -q ';' "$MAIN"; then
    echo "  [FAIL] ae_init_starter: src/main.ae has a semicolon"; sed 's/^/    /' "$MAIN"; exit 1
fi
if ! "$AE" fmt --check "$MAIN" >"$TMPDIR/fmt.log" 2>&1; then
    echo "  [FAIL] ae_init_starter: src/main.ae is not in the formatter's layout"
    sed 's/^/    /' "$TMPDIR/fmt.log" | head -8; exit 1
fi
cd "$TMPDIR/starter" || exit 1
out="$("$AE" run 2>"$TMPDIR/run.log" | tr -d '\r')"
if [ "$out" != "Hello from starter!" ]; then
    echo "  [FAIL] ae_init_starter: ae run printed [$out], expected [Hello from starter!]"
    sed 's/^/    /' "$TMPDIR/run.log" | head -8; exit 1
fi
if ! "$AE" test >"$TMPDIR/test.log" 2>&1 ||
   ! grep -q '^[[:space:]]*1 passed, 0 failed, 1 total[[:space:]]*$' "$TMPDIR/test.log"; then
    echo "  [FAIL] ae_init_starter: expected one passing starter test"
    sed 's/^/    /' "$TMPDIR/test.log" | head -8; exit 1
fi
if ! "$AE" fmt --check tests/main_test.ae >"$TMPDIR/fmt.log" 2>&1; then
    echo "  [FAIL] ae_init_starter: tests/main_test.ae is not in the formatter's layout"
    sed 's/^/    /' "$TMPDIR/fmt.log" | head -8; exit 1
fi
echo "  [PASS] ae_init_starter"
