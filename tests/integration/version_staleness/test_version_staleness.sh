#!/bin/sh
# `ae version` and a failed build say when a newer release exists.
#
# The reason this exists: `ae upgrade` always worked, and nothing ever said to
# run it. Every check in `ae version` compared the binary against its own
# siblings and never against what had been released, so an install 75 releases
# behind reported itself healthy while `ae run` answered from its stale stdlib
# and reported functions added since as undefined.
#
# Hermetic: HOME points at a temp dir and the cache is seeded, so no case here
# reaches the network. That is also the property under test in the last case,
# since `ae version` must answer without it.
#
# Asserts:
#   - behind the latest release: `ae version` names it and points at upgrade
#   - level with it: silent
#   - the comparison is numeric, not lexicographic (0.1000.0 is NEWER than
#     0.627.0, and a string compare says the opposite)
#   - a failed build carries the same hint, on stderr, and prints its
#     diagnostics exactly once
#   - `ae run` does the same, since it has its own copy of that path
#   - level with it, a failed build stays silent
#   - a seeded cache is honoured, so no fetch happens

set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"

[ -x "$AE" ] || { echo "  [SKIP] version_staleness: ae not built"; exit 0; }

TMP="$(mktemp -d)"
cleanup() { rm -rf "$TMP" || :; return 0; }
trap cleanup EXIT
fail() { echo "  [FAIL] $1"; exit 1; }

# USERPROFILE too: get_home_dir() (tools/ae_cache.c) prefers it on Windows and
# only falls back to HOME, so HOME alone leaves a native ae.exe operating on
# the developer's REAL ~/.aether — and this test drives the version manager,
# which writes there. Mirrors dep_resolution / version_gc_dedupe.
HOME="$TMP/home"; export HOME
if command -v cygpath >/dev/null 2>&1; then
    USERPROFILE="$(cygpath -m "$TMP/home")"
else
    USERPROFILE="$TMP/home"
fi
export USERPROFILE
mkdir -p "$HOME/.aether/cache"
CACHE="$HOME/.aether/cache/latest_release"

CUR="$("$AE" version 2>/dev/null | head -1 | awk '{print $2}')"
[ -n "$CUR" ] || fail "could not read the current version"

seed() { printf 'v%s\n' "$1" > "$CACHE"; }

# --- behind: named, with the upgrade command ------------------------------
seed 99.0.0
OUT="$("$AE" version 2>&1)"
case "$OUT" in
  *"newer release is available: 99.0.0"*) ;;
  *) fail "behind: no nudge naming the release. got: $OUT" ;;
esac
case "$OUT" in
  *"ae upgrade"*) ;;
  *) fail "behind: nudge does not name \`ae upgrade\`" ;;
esac

# --- level: silent --------------------------------------------------------
seed "$CUR"
"$AE" version 2>&1 | grep -q "newer release" && fail "level: nudged anyway"

# --- numeric, not lexicographic ------------------------------------------
# The probe is derived from the current minor M (d digits), so it never goes
# stale as releases climb (a hard-coded 0.1000.0 did, the day 0.1000.0 shipped).
#   - M starts with 2-9: 0.1<d zeros>.0 is newer, and strcmp puts it below M,
#     so it must nudge.
#   - M starts with 1: 0.<d-1 nines>.0 is older, and strcmp puts it above M,
#     so it must stay silent.
# A string compare passes every case above and fails this one.
case "$CUR" in
  0.*)
    M="${CUR#0.}"; M="${M%%.*}"
    D=${#M}
    case "$M" in
      [2-9]*)
        NEWER="0.1$(printf '%0*d' "$D" 0).0"
        seed "$NEWER"
        "$AE" version 2>&1 | grep -q "newer release is available: $NEWER" \
          || fail "$NEWER not seen as newer than $CUR (lexicographic compare?)" ;;
      1?*)
        OLDER="0.$(printf '%0*d' $((D - 1)) 0 | tr 0 9).0"
        seed "$OLDER"
        "$AE" version 2>&1 | grep -q "newer release" \
          && fail "$OLDER seen as newer than $CUR (lexicographic compare?)" ;;
    esac ;;
esac

# --- a failed build carries the hint, once, on stderr ---------------------
printf 'main() { x = no_such_function_anywhere() }\n' > "$TMP/bad.ae"
seed 99.0.0
ERR="$("$AE" build "$TMP/bad.ae" -o "$TMP/bad" 2>&1 1>/dev/null || :)"
case "$ERR" in
  *"newer release is available"*) ;;
  *) fail "failed build: no hint on stderr" ;;
esac
# Count the DIAGNOSTIC HEADER, not every mention of the name. A diagnostic
# also renders the offending source line, which contains the name, so
# counting mentions conflates "printed twice" with "printed once, with a
# snippet" and breaks the moment a diagnostic gains context.
N="$(printf '%s\n' "$ERR" | grep -c "^error\[.*Undefined function 'no_such_function_anywhere'" || :)"
[ "$N" -eq 1 ] || fail "failed build: diagnostics repeated ($N times, expected the error once)"
printf '%s\n' "$ERR" | grep -q '\[diag\]' && fail "failed build: internal [diag] output shipped to the user"

# --- `ae run` fails the same way, once ------------------------------------
# A separate call site with its own copy of the failure path, so it needs its
# own case; the two drifted apart before, one carrying [diag] output.
seed 99.0.0
ERR="$("$AE" run "$TMP/bad.ae" 2>&1 1>/dev/null || :)"
case "$ERR" in
  *"newer release is available"*) ;;
  *) fail "failed run: no hint on stderr" ;;
esac
N="$(printf '%s\n' "$ERR" | grep -c "^error\[.*Undefined function 'no_such_function_anywhere'" || :)"
[ "$N" -eq 1 ] || fail "failed run: diagnostics repeated ($N times)"
printf '%s\n' "$ERR" | grep -q '\[diag\]' && fail "failed run: internal [diag] output shipped"

# --- level: a failed build stays silent -----------------------------------
seed "$CUR"
ERR="$("$AE" build "$TMP/bad.ae" -o "$TMP/bad" 2>&1 1>/dev/null || :)"
case "$ERR" in
  *"newer release is available"*) fail "level: failed build nudged anyway" ;;
esac

# --- the seeded cache is honoured, so nothing was fetched -----------------
[ "$(cat "$CACHE")" = "v$CUR" ] || fail "cache overwritten: a fetch happened despite a fresh cache"

echo "  [PASS] version_staleness"
