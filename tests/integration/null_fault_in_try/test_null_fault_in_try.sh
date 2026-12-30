#!/bin/sh
# AETHER_CATCH_SIGNALS=1 makes a read through a null pointer a panic a `try`
# catches in a program with no actors too: it acted only inside an actor's
# step. The frame's defers run, as for any panic. Without a `try`, without
# the variable, or for a wild pointer, the program still dies of the signal.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
export AETHER_HOME="$ROOT"
. "$ROOT/tests/lib/same_bytes.sh"

case "$(uname -s 2>/dev/null)" in
    MINGW*|MSYS*|CYGWIN*|Windows_NT)
        echo "  [SKIP] null_fault_in_try: no POSIX signals"; exit 0 ;;
esac

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP" || true' EXIT
ulimit -c 0 2>/dev/null || true
fail() { echo "  [FAIL] null_fault_in_try: $1"; [ -n "$2" ] && sed 's/^/        /' "$2" | head -30; exit 1; }

for p in probe untried wild; do
    "$AE" build "$SCRIPT_DIR/$p.ae" -o "$TMP/$p" > "$TMP/build.log" 2>&1 || fail "$p did not build" "$TMP/build.log"
done

cat > "$TMP/want" <<'W'
defer held 2
caught signal: SIGSEGV (null pointer access)
defer held 2
caught signal: SIGSEGV (null pointer access)
defer held 2
inner -1
outer kept 7
after
W
AETHER_CATCH_SIGNALS=1 "$TMP/probe" > "$TMP/got" 2>&1 || fail "the program died" "$TMP/got"
sed 's/SIGBUS (bus error)/SIGSEGV (null pointer access)/' "$TMP/got" > "$TMP/said"
same_bytes "$TMP/said" "$TMP/want" || fail "it printed" "$TMP/got"

if "$TMP/probe" > "$TMP/got" 2>&1; then fail "without AETHER_CATCH_SIGNALS the fault was caught" "$TMP/got"; fi
for p in untried wild; do
    if AETHER_CATCH_SIGNALS=1 "$TMP/$p" > "$TMP/got" 2>&1; then fail "$p: the fault was caught" "$TMP/got"; fi
    grep -q caught "$TMP/got" && fail "$p: the fault was caught" "$TMP/got"
done
echo "  [PASS] null_fault_in_try: a null read in a try is its panic, and other faults are not"
