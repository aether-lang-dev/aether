#!/bin/sh
# std.deadline in an --emit=lib library (#4282): the script catches its own
# deadline, the host's ends the call past every `try`, and neither is left
# for the call after. A plain program that does not import std.deadline has
# no safe points.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
AETHERC="$ROOT/build/aetherc"
export AETHER_HOME="$ROOT"
. "$ROOT/tests/lib/same_bytes.sh"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP" || true' EXIT
fail() { echo "  [FAIL] deadline_in_library: $1"; [ -n "$2" ] && sed 's/^/        /' "$2" | head -30; exit 1; }

printf 'main() {\n    int i = 0\n    while i < 3 { i = i + 1 }\n    println("${i}")\n}\n' > "$TMP/plain.ae"
"$AETHERC" "$TMP/plain.ae" "$TMP/plain.c" > "$TMP/log" 2>&1 || fail "aetherc" "$TMP/log"
grep -q 'aether_caps_armed\|aether_limit_poll' "$TMP/plain.c" && fail "a safe point in a program with no deadline"

# In one that does, each loop has one, and so has a function that ends by
# calling itself, which the C compiler makes a loop of.
cat > "$TMP/uses.ae" <<'A'
import std.deadline
again(n: int) -> int { return again((n * 7 + 1) % 1000003) }
fib(n: int) -> int {
    if n < 2 { return n }
    return fib(n - 1) + fib(n - 2)
}
main() {
    int i = 0
    while i < 3 { i = i + 1 }
    for (int k = 0; k < 3; k++) { i = i + k }
    try { deadline.within_ms(1, || { println("${fib(i)}") }) } catch why { println("${again(1)}") }
}
A
"$AETHERC" "$TMP/uses.ae" "$TMP/uses.c" > "$TMP/log" 2>&1 || fail "aetherc" "$TMP/log"
n=$(grep -c 'aether_limit_poll();' "$TMP/uses.c")
[ "$n" = 3 ] || fail "$n safe points, not 3"

case "$(uname -s 2>/dev/null)" in
    MINGW*|MSYS*|CYGWIN*|Windows_NT) lib="$TMP/limited.dll"; exe=.exe ;;
    Darwin) lib="$TMP/liblimited.dylib"; exe= ;;
    *) lib="$TMP/liblimited.so"; exe= ;;
esac
"$AE" build "$SCRIPT_DIR/limited.ae" --emit=lib -o "$lib" > "$TMP/log" 2>&1 || fail "library build" "$TMP/log"
"${CC:-cc}" -I"$ROOT/include" -I"$ROOT/runtime/actors" -I"$ROOT/runtime" "$SCRIPT_DIR/host.c" "$lib" -Wl,-rpath,"$TMP" -o "$TMP/host$exe" > "$TMP/log" 2>&1 || fail "host build" "$TMP/log"
cat > "$TMP/want" <<'W'
own 1 outcome 0
host first 0 outcome 2
swallow 0 outcome 2
own under host 1 outcome 0
later 100 outcome 0
slow 0 outcome 2
W
"$TMP/host$exe" > "$TMP/raw" 2>&1 || fail "the host failed" "$TMP/raw"
tr -d '\r' < "$TMP/raw" > "$TMP/got"
same_bytes "$TMP/got" "$TMP/want" || fail "the host printed" "$TMP/got"
echo "  [PASS] deadline_in_library: a script's own deadline, and its host's over it"
