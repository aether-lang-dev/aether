#!/bin/sh
# #4022: a local first bound to a real pointer and re-bound to a string.
#
# A string local is a place that holds a counted string (R2), so such a
# local became one: the C variable was a `const char*`, and the first
# binding's pointer went in through a string place's take, which copies a
# pointer that is no counted string as C text. A handle bound from a `ptr!`
# call (`big, err = audio.stream_open(...)`, then `big, n = make_pcm(...)`)
# was replaced by a copy of whatever bytes it pointed at, and a later
# `audio.unload(big)` got the copy. Refused at the re-bind, plain or in a
# tuple slot. A local first bound to `null` is no pointer yet: it may still
# become a string (`s = null` then `s = "x"`), and a string re-bound to a
# pointer is AETHER_ERR_PTR_INTO_STRING as before.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
NAME=ptr_local_string_rebind
AE="$ROOT/build/ae"
AETHERC="$ROOT/build/aetherc"
if [ ! -x "$AETHERC" ] && [ -x "$ROOT/build/aetherc.exe" ]; then
    AETHERC="$ROOT/build/aetherc.exe"; AE="$ROOT/build/ae.exe"
fi
if [ ! -x "$AETHERC" ]; then
    echo "  [SKIP] $NAME: aetherc not built"
    exit 0
fi

tmp="$(mktemp -d)"
trap 'rm -rf "$tmp" || true' EXIT
fail=0

expect_error() {  # file, pattern, label
    out="$(AETHER_HOME="$ROOT" "$AETHERC" "$1" "$tmp/out.c" 2>&1)"
    if ! printf '%s' "$out" | grep -q "$2"; then
        echo "  [FAIL] $NAME: $3"
        printf '%s\n' "$out" | grep -E "^error|-->" | head -4 | sed 's/^/        /'
        fail=1
    fi
}

cat > "$tmp/plain.ae" <<'AE'
extern malloc(n: int) -> ptr
extern free(p: ptr)
main() {
    a = malloc(4)
    free(a)
    a = "now a string"
    println(a)
}
AE
expect_error "$tmp/plain.ae" "cannot re-bind 'a' as string: it was bound as ptr" \
    "a pointer local re-bound to a string was not refused"

cat > "$tmp/slot.ae" <<'AE'
extern malloc(n: int) -> ptr
extern free(p: ptr)
open_it(n: int) -> ptr! {
    if n == 0 { return null, "zero" }
    return malloc(n)
}
pair() -> (string, int) {
    return "abc", 3
}
main() {
    big, e3 = open_it(16)
    if big != null { free(big) }
    println(e3)
    big, bn = pair()
    println("${big} ${bn}")
}
AE
expect_error "$tmp/slot.ae" "cannot re-bind 'big' as string: it was bound as ptr" \
    "a tuple slot re-binding a pointer local to a string was not refused"

cat > "$tmp/cstr.ae" <<'AE'
extern getenv(n: string) -> ptr
main() {
    p = getenv("PATH")
    p = "fallback"
    println(p)
}
AE
expect_error "$tmp/cstr.ae" "cannot re-bind 'p' as string: it was bound as ptr" \
    "a C string pointer local re-bound to a string was not refused"

# Near miss: a local first bound to null becomes a string, and runs.
cat > "$tmp/null_first.ae" <<'AE'
main() {
    s = null
    s = "abc"
    println(s)
}
AE
out="$(AETHER_HOME="$ROOT" "$AE" run "$tmp/null_first.ae" 2>&1)"
if ! printf '%s\n' "$out" | grep -qx "abc"; then
    echo "  [FAIL] $NAME: 's = null' then 's = \"abc\"' no longer compiles and prints abc"
    printf '%s\n' "$out" | head -6 | sed 's/^/        /'
    fail=1
fi

[ "$fail" = 0 ] && echo "  [PASS] $NAME: a pointer local is not re-bound to a string; a null-first one still is"
exit $fail
