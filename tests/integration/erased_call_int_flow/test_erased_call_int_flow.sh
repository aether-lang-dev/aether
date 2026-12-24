#!/bin/sh
# `r = call(f)` through an erased `fn` binds an int. Used as a pointer, a
# string or a struct (returned from a function giving one, passed where one
# is wanted), that int was the low half of a pointer and the program crashed
# later, far from the call. Those uses are compile errors at the use, naming
# the binding's type to give; a use as an int, and a typed binding, are not.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AETHERC="$ROOT/build/aetherc"

if [ ! -x "$AETHERC" ] && [ ! -x "$AETHERC.exe" ]; then
    echo "  [SKIP] erased_call_int_flow: $AETHERC not built"
    exit 0
fi

tmp="$(mktemp -d)"
trap 'rm -rf "$tmp" || true' EXIT
fail=0

compile() { AETHER_HOME="$ROOT" "$AETHERC" "$1" "$tmp/out.c" 2>&1; }

expect_error() {  # file, pattern, label
    out="$(compile "$1")"
    if ! printf '%s' "$out" | grep -q "$2"; then
        echo "  [FAIL] erased_call_int_flow: $3"
        printf '%s\n' "$out" | grep -E "^error|-->" | head -4 | sed 's/^/        /'
        fail=1
    fi
}

expect_ok() {  # file, label
    out="$(compile "$1")"
    if printf '%s' "$out" | grep -q "^error"; then
        echo "  [FAIL] erased_call_int_flow: $2"
        printf '%s\n' "$out" | grep -E "^error|-->" | head -4 | sed 's/^/        /'
        fail=1
    fi
}

cat > "$tmp/ret.ae" <<'AE'
import std.list
apply(f: fn) -> ptr {
    r = call(f)
    return r
}
main() {
    l = apply(|| {
        l = list.new()
        return l
    })
    println("${list.size(l)}")
}
AE
expect_error "$tmp/ret.ae" "'r' is an int, which the function's return wants as ptr" "returning an untyped erased result from -> ptr is not refused"
expect_error "$tmp/ret.ae" "ret.ae:4:12" "the error does not point at the returned binding"
expect_error "$tmp/ret.ae" "let r: ptr = call" "the error does not say what type to give"

cat > "$tmp/arg.ae" <<'AE'
struct Box {
    n: int
}
show(b: *Box) {
    println("${b.n}")
}
run(f: fn) {
    r = call(f)
    show(r)
}
main() {
    run(|| {
        b = Box { n: 1 }
        return &b
    })
}
AE
expect_error "$tmp/arg.ae" "'r' is an int, which show's parameter 'b' wants as" "passing an untyped erased result to a struct-pointer parameter is not refused"

cat > "$tmp/fine.ae" <<'AE'
import std.list
total(n: int) -> int { return n + 1 }
apply(f: fn) -> ptr {
    let r: ptr = call(f)
    return r
}
count(f: fn) -> int {
    n = call(f)
    return total(n)
}
store(f: fn) -> int {
    l = list.new()
    v = call(f)
    list.add(l, v)
    return list.size(l)
}
main() {
    l = apply(|| { return list.new() })
    println("${list.size(l)} ${count(|| { return 41 })} ${store(|| { return 7 })}")
}
AE
expect_ok "$tmp/fine.ae" "a typed binding, an int used as an int, or an int into a ptr parameter, is refused"

if [ "$fail" = 0 ]; then
    echo "  [PASS] erased_call_int_flow: returned and passed as a pointer refused; typed and int uses compile"
fi
exit $fail
