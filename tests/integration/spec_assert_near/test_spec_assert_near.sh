#!/bin/sh
# std.spec's float assertion and the optional message of its flat
# assertions. The thing under test is failure text, so probe.ae fails
# most of its cases on purpose and this reads what it printed.
#
# Pinned properties:
#   1. assert_near passes within the tolerance, and an infinity is near
#      itself; it fails outside it, printing expected, tolerance and got,
#   2. a NaN is never near anything, whatever the tolerance,
#   3. a negative tolerance is reported as such,
#   4. expect_float(v).to_be_near(e, t, msg) does the same, fluently,
#   5. a flat assertion with no message names the running case; with one,
#      the message is used; outside any case it says "assertion",
#   6. two cases pass and seven assertions fail (six cases and the one
#      outside any case), and the probe exits non-zero
#      (a green probe would make every grep above vacuous).

set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
[ -n "${EXE_EXT:-}" ] && AE="$AE$EXE_EXT"

[ -x "$AE" ] || { echo "  [SKIP] spec_assert_near: ae not built"; exit 0; }

cd "$ROOT" || exit 1
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP" || true' EXIT

fail() {
    echo "  [FAIL] spec_assert_near: $1"
    [ -f "$TMP/plain.log" ] && sed 's/^/        /' "$TMP/plain.log"
    exit 1
}

AETHER_HOME="$ROOT" "$AE" run "$SCRIPT_DIR/probe.ae" >"$TMP/out.log" 2>&1 && probe_rc=0 || probe_rc=$?
sed 's/\x1b\[[0-9;]*m//g' "$TMP/out.log" > "$TMP/plain.log"

[ "$probe_rc" -ne 0 ] || fail "probe exited 0: its assertions were supposed to fail"

# 1
grep -q "✓ within tolerance passes" "$TMP/plain.log" || fail "a value within tolerance failed"
grep -q "✓ infinity near itself passes" "$TMP/plain.log" || fail "an infinity was not near itself"
grep -q "FAIL: paid: expected 300 (within 0.001), got 300.5" "$TMP/plain.log" \
    || fail "assert_near outside tolerance: wrong or missing text"
# 2
grep -q "FAIL: nan is never near: expected 1 (within 1000), got " "$TMP/plain.log" \
    || fail "a NaN passed assert_near"
# 3
grep -q "FAIL: negative tolerance: tolerance -0.5 is negative" "$TMP/plain.log" \
    || fail "a negative tolerance was not reported"
# 4
grep -q "FAIL: hours: expected 2 (within 0.1), got 2.5" "$TMP/plain.log" \
    || fail "to_be_near outside tolerance: wrong or missing text"
# 5
grep -q "FAIL: 150 grain go in: expected 150, got 149" "$TMP/plain.log" \
    || fail "an assertion with no message did not take the case's name"
grep -q "FAIL: taken: expected 'b', got 'a'" "$TMP/plain.log" \
    || fail "an assertion's own message was not used"
grep -q "FAIL: assertion: expected true" "$TMP/plain.log" \
    || fail "an assertion outside any case did not say 'assertion'"
# 6
grep -q "2 passing" "$TMP/plain.log" || fail "expected 2 passing cases"
grep -q "7 failing" "$TMP/plain.log" || fail "expected 7 failures"

echo "  [PASS] spec_assert_near"
