#!/bin/sh
# #4018: a message literal kept as a value.
#
# `Add { n: 2 }` is a message literal where it is sent, asked or replied
# (`c ! Add { n: 2 }`, `try_send(c, Add { n: 2 })`, `c ? Get {}`,
# `reply Got { v: 1 }`). Anywhere else it was parsed as a struct literal of
# a struct nothing declared: `a = Add { n: 2 }` compiled with no type, and
# every use of `a` failed with an error naming something else (`c ! a`:
# "`!` requires an optional"). It is refused at the literal, naming the
# message and where it goes.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
NAME=message_literal_place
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

cat > "$tmp/kept.ae" <<'AE'
message Add { n: int }
actor C { receive { Add(n) -> { println("got ${n}") } } }
main() {
    a = Add { n: 2 }
    c = spawn(C())
    c ! a
    wait_for_idle()
}
AE
expect_error "$tmp/kept.ae" "'Add' is a message, and a message literal is written where it is sent" \
    "a message literal bound to a local was not refused at the literal"
expect_error "$tmp/kept.ae" "kept.ae:4:9" \
    "the refusal does not point at the literal"

cat > "$tmp/unused.ae" <<'AE'
message Add { n: int }
main() {
    a = Add { m: 2 }
}
AE
expect_error "$tmp/unused.ae" "'Add' is a message, and a message literal" \
    "an unused message literal bound to a local compiled"

# Near miss: every place a message literal goes still compiles and runs.
cat > "$tmp/places.ae" <<'AE'
message Add { n: int }
message Get {}
message Got { v: int }
actor C {
    state total = 0
    receive {
        Add(n) -> { total = total + n }
        Get -> { reply Got { v: total } }
    }
}
main() {
    c = spawn(C())
    c ! Add { n: 2 }
    try_send(c, Add { n: 3 })
    wait_for_idle()
    r = c ? Get {}
    println("total ${r}")
}
AE
out="$(AETHER_HOME="$ROOT" "$AE" run "$tmp/places.ae" 2>&1)"
if ! printf '%s\n' "$out" | grep -qx "total 5"; then
    echo "  [FAIL] $NAME: a send, try_send, ask or reply literal no longer works"
    printf '%s\n' "$out" | head -6 | sed 's/^/        /'
    fail=1
fi

[ "$fail" = 0 ] && echo "  [PASS] $NAME: a message literal kept as a value is refused at the literal; sends, asks and replies are not"
exit $fail
