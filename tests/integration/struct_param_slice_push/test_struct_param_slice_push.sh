#!/bin/sh
# A push into a slice field of a struct taken by value (`add(l: Lane) {
# l.xs.push(1) }`) was lost without a word: the struct is a copy and its
# slice shares the caller's buffer, so the caller's length never changed
# (and the buffer could move under it). It is refused as E0901 is for a
# slice parameter; through a `*Lane`, and on a local struct, it is allowed.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AETHERC="$ROOT/build/aetherc"
AE="$ROOT/build/ae"

if [ ! -x "$AETHERC" ] && [ ! -x "$AETHERC.exe" ]; then
    echo "  [SKIP] struct_param_slice_push: $AETHERC not built"
    exit 0
fi

tmp="$(mktemp -d)"
trap 'rm -rf "$tmp" || true' EXIT
fail=0

cat > "$tmp/lost.ae" <<'AE'
struct Lane { xs: int[] }
add(l: Lane) {
    l.xs.push(1)
}
main() {
    int[] e = []
    l = Lane { xs: e }
    add(l)
    println("${l.xs.len}")
}
AE
out="$(AETHER_HOME="$ROOT" "$AETHERC" "$tmp/lost.ae" "$tmp/out.c" 2>&1)"
if ! printf '%s' "$out" | grep -q "cannot push to 'l.xs': 'l' is a parameter"; then
    echo "  [FAIL] struct_param_slice_push: a push into a by-value struct parameter's slice is not refused"
    printf '%s\n' "$out" | grep -E "^error|-->" | head -4 | sed 's/^/        /'
    fail=1
fi
if ! printf '%s' "$out" | grep -q "lost.ae:3:"; then
    echo "  [FAIL] struct_param_slice_push: the error does not point at the push"
    fail=1
fi

cat > "$tmp/kept.ae" <<'AE'
struct Lane { xs: int[] }
add(l: *Lane) {
    l.xs.push(1)
}
main() {
    int[] e = []
    l = Lane { xs: e }
    add(&l)
    l.xs.push(2)
    println("${l.xs.len}")
}
AE
out="$(cd "$tmp" && AETHER_HOME="$ROOT" "$AE" run kept.ae 2>&1)"
if [ "$(printf '%s\n' "$out" | tail -1)" != "2" ]; then
    echo "  [FAIL] struct_param_slice_push: a push through *Lane, or on a local, does not build and keep it"
    printf '%s\n' "$out" | tail -4 | sed 's/^/        /'
    fail=1
fi

if [ "$fail" = 0 ]; then
    echo "  [PASS] struct_param_slice_push: refused on a by-value struct parameter; kept through a pointer and on a local"
fi
exit $fail
