#!/bin/sh
# Wycheproof adversarial vector suite: ML-DSA (FIPS 204) verification,
# ML-DSA-44/-65/-87, every case of mldsa_N_verify_test.json.
#
# About 630 cases take a few seconds, so this driver sweeps all of them by
# default, with no separate nightly-full step. WYCHEPROOF_STRIDE=N can thin
# it if ever needed.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
cd "$ROOT" || exit 1

AE="$ROOT/build/ae"
[ -n "${EXE_EXT:-}" ] && AE="$AE$EXE_EXT"
[ -x "$AE" ] || { echo "  [FAIL] wycheproof_mldsa: build/ae missing (run make)"; exit 1; }

out="$("$AE" run "tests/integration/wycheproof/wp_mldsa.ae" 2>&1)"
if printf '%s' "$out" | grep -q "^ALL PASS"; then
    printf '%s\n' "$out" | grep "^wycheproof" | sed 's/^/  [PASS] /'
    exit 0
fi
echo "  [FAIL] wycheproof mldsa:"
printf '%s\n' "$out" | tail -16 | sed 's/^/        /'
exit 1
