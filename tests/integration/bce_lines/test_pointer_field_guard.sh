#!/bin/sh
# A slice field through a pointer, guarded on its own length just before
# its index (ae3d#1607): `if i < 0 || i >= b.view.len { return }` then
# `b.view[i]`, for `b: *Box`. Another path to the struct could change the
# field, but only by running code or storing: when the guard's condition
# and every statement after it do neither (reads, arithmetic, new locals,
# a return of such a value), the length tested is the length indexed. A
# call or a store anywhere in that stretch keeps the check.
set -eu
root=$(cd "$(dirname "$0")/../../.." && pwd)
compiler="$root/build/aetherc"
ae="$root/build/ae"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cd "$tmp"
export AETHER_CACHE_DIR="$tmp/cache"

cat > pf.ae <<'AE'
struct Box { count: int, view: int[] }
shrink(b: *Box) -> int {
    b.view = b.view[0..1]
    return 0
}

field_view(b: *Box, i: int) -> int {
    if i < 0 || i >= b.view.len { return -1 }
    return b.view[i]
}
with_locals(b: *Box, i: int) -> int {
    if i < 0 || i >= b.view.len { return -1 }
    j = i * 2
    return b.view[i] + j
}
call_between(b: *Box, i: int) -> int {
    if i < 0 || i >= b.view.len { return -1 }
    k = shrink(b)
    return b.view[i] + k
}
call_in_return(b: *Box, i: int) -> int {
    if i < 0 || i >= b.view.len { return -1 }
    return shrink(b) + b.view[i]
}
call_in_guard(b: *Box, i: int) -> int {
    if i < 0 || i >= b.view.len || shrink(b) > 0 { return -1 }
    return b.view[i]
}
store_between(b: *Box, c: *Box, i: int) -> int {
    if i < 0 || i >= b.view.len { return -1 }
    c.view = c.view[0..1]
    return b.view[i]
}
main() {
    xs = make([]int, 4)
    for (k = 0; k < 4; k++) { xs[k] = k + 1 }
    b = Box { count: 4, view: xs[..] }
    println(field_view(&b, 3))
    println(field_view(&b, 4))
    println(with_locals(&b, 2))
    try { println(call_between(&b, 3)) } catch e { println("call_between refused") }
    b.view = xs[..]
    try { println(call_in_return(&b, 3)) } catch e { println("call_in_return refused") }
    b.view = xs[..]
    try { println(call_in_guard(&b, 3)) } catch e { println("call_in_guard refused") }
    b.view = xs[..]
    try { println(store_between(&b, &b, 3)) } catch e { println("store_between refused") }
}
AE

"$compiler" --bce-lines pf.ae out.c 2> report || { cat report; exit 1; }
decision() {
    awk -v line="$1" '
        match($0, /^pf\.ae:[0-9]+ +kept=[0-9]+ elided=[0-9]+/) {
            split(substr($0, RSTART, RLENGTH), f, /[: =]+/)
            if (f[2] == line) { print f[4], f[6]; found = 1 }
        }
        END { if (!found) print "none" }' report
}
expect() {
    got=$(decision "$1")
    [ "$got" = "$2" ] || { echo "line $1 ($3): want kept/elided $2, got $got" >&2; cat report >&2; exit 1; }
}
# Proven.
expect 9 "0 1" "guarded just before"
expect 14 "0 1" "new locals between"
# Kept.
expect 19 "1 0" "a call between"
expect 23 "1 0" "a call in the return"
expect 27 "1 0" "a call in the guard"
expect 32 "1 0" "a store through another pointer"

out=$("$ae" run pf.ae 2>&1) || { echo "$out"; exit 1; }
[ "$out" = "$(printf '4\n-1\n7\ncall_between refused\ncall_in_return refused\ncall_in_guard refused\nstore_between refused')" ] || { echo "unexpected output: $out" >&2; exit 1; }
echo "  [PASS] bce_lines: a pointer's slice field guarded just before"
